#pragma once

// ---------------------------------------------------------------------------
// Instalacion directa de un zip: se instala MIENTRAS se baja, sin guardar el zip
// en la SD.
//
// Como funciona:
//   1. readIndex(): con unas pocas lecturas por rango (el final del zip y su
//      directorio central) se sabe el nombre, tamano, compresion, CRC y posicion
//      de cada archivo.
//   2. El que llama arma un Plan: que archivo del zip va a que ruta de la SD.
//   3. run(): se pide el zip a la red por rangos, EN ORDEN, y tres hilos trabajan
//      a la vez:
//          red (hilo que llama)  ->  descomprimir + CRC  ->  escribir en la SD
//      Cada archivo se descomprime y se escribe en su lugar a medida que llega.
//      Asi el tiempo total es el del tramo mas lento, no la suma de bajar y
//      despues extraer, y no hace falta espacio para el zip.
//
// Seguridad de los datos:
//   - Cada archivo se verifica por tamano y CRC32 antes de darlo por bueno.
//   - Si se corta la red a la mitad, se reanuda desde el INICIO DEL ARCHIVO en
//     curso (no desde cero) y se reintenta unas veces.
//   - Un error de datos (CRC, formato) o de disco NO se reintenta: el que llama
//     decide (normalmente vuelve al camino de siempre: bajar el zip y extraerlo).
//
// Todo en este header (sin .cpp) para no tocar el Makefile. No depende de curl:
// los bytes salen de un nspinstall::ByteSource (HttpByteSource en la consola, un
// origen simulado en las pruebas).
// ---------------------------------------------------------------------------

#include <zlib.h>
#include "CoreAffinity.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <errno.h>
#include <fcntl.h>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Cancel.hpp"
#include "nspinstall/ByteSource.hpp"

namespace zipdirect {

// ---------------------------------------------------------------------------
// Lectura de enteros little-endian
// ---------------------------------------------------------------------------
inline std::uint16_t rd16(const std::uint8_t* p)
{
	return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}
inline std::uint32_t rd32(const std::uint8_t* p)
{
	return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
	       (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
inline std::uint64_t rd64(const std::uint8_t* p)
{
	return static_cast<std::uint64_t>(rd32(p)) | (static_cast<std::uint64_t>(rd32(p + 4)) << 32);
}

// ---------------------------------------------------------------------------
// Indice del zip
// ---------------------------------------------------------------------------
struct Entry
{
	std::string name;
	std::uint16_t method = 0; // 0 = guardado, 8 = deflate
	std::uint16_t flags = 0;
	std::uint64_t csize = 0;  // comprimido
	std::uint64_t usize = 0;  // descomprimido
	std::uint64_t pos = 0;    // posicion de la cabecera local dentro del zip
	std::uint32_t crc = 0;
	std::string unsupported;  // no vacio: motivo por el que no se puede leer en modo directo

	bool isDir() const { return !name.empty() && name.back() == '/'; }
};

struct Index
{
	std::uint64_t total = 0;    // lo que pesa el zip
	std::uint64_t cdOffset = 0; // donde empieza el directorio central
	std::vector<Entry> entries; // ordenadas por posicion en el zip
	std::unordered_map<std::string, std::size_t> byName; // nombre -> posicion en entries (si se repite, gana la ultima)
	std::string why;            // por que no se pudo leer (para el registro)

	// posicion en entries, o -1
	long find(const std::string& n) const
	{
		auto it = byName.find(n);
		return it == byName.end() ? -1 : static_cast<long>(it->second);
	}
};

// Lee el indice del zip con lecturas por rango. false (con idx.why) si el zip no
// se puede leer en modo directo; en ese caso el que llama usa el camino normal.
inline bool readIndex(nspinstall::ByteSource& src, std::uint64_t total, Index& idx)
{
	idx = Index();
	idx.total = total;

	if (total < 22)
	{
		idx.why = "no es un zip (muy pequeno)";
		return false;
	}

	// 1. el registro final (EOCD) esta en los ultimos 22 + 65535 bytes
	const std::uint64_t tailLen = std::min<std::uint64_t>(total, 65536 + 22);
	const std::uint64_t tailStart = total - tailLen;
	std::vector<std::uint8_t> tail(static_cast<std::size_t>(tailLen));
	if (!src.Read(tailStart, tail.data(), tail.size()))
	{
		idx.why = "no se pudo leer el final del zip";
		return false;
	}

	long eocd = -1;
	for (long p = static_cast<long>(tail.size()) - 22; p >= 0; --p)
	{
		if (rd32(&tail[static_cast<std::size_t>(p)]) != 0x06054b50u)
			continue;
		const std::uint16_t commentLen = rd16(&tail[static_cast<std::size_t>(p) + 20]);
		if (static_cast<std::uint64_t>(p) + 22 + commentLen <= tail.size())
		{
			eocd = p;
			break;
		}
	}
	if (eocd < 0)
	{
		idx.why = "no es un zip (sin registro final)";
		return false;
	}

	const std::uint8_t* e = &tail[static_cast<std::size_t>(eocd)];
	if (rd16(e + 4) != 0 || rd16(e + 6) != 0)
	{
		idx.why = "zip en varios discos";
		return false;
	}
	std::uint64_t count = rd16(e + 10);
	std::uint64_t cdSize = rd32(e + 12);
	std::uint64_t cdOffset = rd32(e + 16);

	// 2. zip64: los campos que no caben en 32 bits van en otro registro
	if (count == 0xFFFFu || cdSize == 0xFFFFFFFFu || cdOffset == 0xFFFFFFFFu)
	{
		if (eocd < 20 || rd32(&tail[static_cast<std::size_t>(eocd) - 20]) != 0x07064b50u)
		{
			idx.why = "zip64 sin localizador";
			return false;
		}
		const std::uint64_t off64 = rd64(&tail[static_cast<std::size_t>(eocd) - 20 + 8]);
		if (off64 > total || total - off64 < 56)
		{
			idx.why = "registro zip64 fuera del archivo";
			return false;
		}
		std::uint8_t rec[56];
		if (off64 >= tailStart && off64 - tailStart + 56 <= tail.size())
			std::memcpy(rec, &tail[static_cast<std::size_t>(off64 - tailStart)], 56);
		else if (!src.Read(off64, rec, 56))
		{
			idx.why = "no se pudo leer el registro zip64";
			return false;
		}
		if (rd32(rec) != 0x06064b50u)
		{
			idx.why = "registro zip64 invalido";
			return false;
		}
		count = rd64(rec + 32);
		cdSize = rd64(rec + 40);
		cdOffset = rd64(rec + 48);
	}

	if (cdSize == 0 || cdSize > (64ull << 20) || cdOffset > total || cdSize > total - cdOffset)
	{
		idx.why = "directorio del zip raro";
		return false;
	}
	idx.cdOffset = cdOffset;

	// 3. el directorio central
	std::vector<std::uint8_t> cd(static_cast<std::size_t>(cdSize));
	if (!src.Read(cdOffset, cd.data(), cd.size()))
	{
		idx.why = "no se pudo leer el directorio del zip";
		return false;
	}

	std::size_t p = 0;
	while (p + 46 <= cd.size() && rd32(&cd[p]) == 0x02014b50u)
	{
		const std::uint8_t* h = &cd[p];
		Entry en;
		en.flags = rd16(h + 8);
		en.method = rd16(h + 10);
		en.crc = rd32(h + 16);
		en.csize = rd32(h + 20);
		en.usize = rd32(h + 24);
		const std::size_t nlen = rd16(h + 28), elen = rd16(h + 30), clen = rd16(h + 32);
		en.pos = rd32(h + 42);
		if (p + 46 + nlen + elen + clen > cd.size())
		{
			idx.why = "directorio del zip cortado";
			return false;
		}
		en.name.assign(reinterpret_cast<const char*>(h + 46), nlen);

		// zip64: lo que no cabe en 32 bits va en el extra 0x0001, en este orden
		const std::uint8_t* ex = h + 46 + nlen;
		std::size_t q = 0;
		while (q + 4 <= elen)
		{
			const std::uint16_t id = rd16(ex + q), sz = rd16(ex + q + 2);
			if (q + 4 + sz > elen)
				break;
			if (id == 0x0001)
			{
				std::size_t r = q + 4;
				const std::size_t endx = q + 4 + sz;
				if (en.usize == 0xFFFFFFFFu && r + 8 <= endx) { en.usize = rd64(ex + r); r += 8; }
				if (en.csize == 0xFFFFFFFFu && r + 8 <= endx) { en.csize = rd64(ex + r); r += 8; }
				if (en.pos == 0xFFFFFFFFu && r + 8 <= endx) { en.pos = rd64(ex + r); r += 8; }
			}
			q += 4 + sz;
		}

		if (en.flags & 1)
			en.unsupported = "cifrado";
		else if (en.method != 0 && en.method != 8)
			en.unsupported = "compresion " + std::to_string(en.method);
		else if (en.pos >= cdOffset || en.csize > cdOffset)
			en.unsupported = "posicion o tamano raros";
		else if (en.method == 0 && en.csize != en.usize)
			en.unsupported = "guardado con tamanos distintos";

		idx.entries.push_back(std::move(en));
		p += 46 + nlen + elen + clen;
		if (idx.entries.size() > 200000)
		{
			idx.why = "demasiados archivos";
			return false;
		}
	}
	if (idx.entries.empty())
	{
		idx.why = "zip vacio";
		return false;
	}

	// 4. por posicion en el zip (el orden en que llegan los bytes)
	std::stable_sort(idx.entries.begin(), idx.entries.end(),
	                 [](const Entry& a, const Entry& b) { return a.pos < b.pos; });

	// Cada entrada ocupa [pos, pos + 30 + nombre + datos): si dos se pisan, o una
	// invade el directorio central, el zip es raro y no se instala en vivo.
	for (std::size_t i = 0; i < idx.entries.size(); ++i)
	{
		const Entry& en = idx.entries[i];
		const std::uint64_t end = en.pos + 30 + en.name.size() + en.csize;
		const std::uint64_t limit = (i + 1 < idx.entries.size()) ? idx.entries[i + 1].pos : cdOffset;
		if (end > limit)
		{
			idx.why = "entradas del zip superpuestas";
			return false;
		}
		idx.byName[en.name] = i;
	}
	return true;
}

// Lee UN archivo chico del zip entero a memoria (manifest.install, info.json...),
// descomprimido y con CRC verificado.
inline bool readEntryBytes(nspinstall::ByteSource& src, const Index& idx, const Entry& en, std::string& out,
                           std::uint64_t maxSize, std::string& why)
{
	out.clear();
	if (!en.unsupported.empty())
	{
		why = en.unsupported;
		return false;
	}
	if (en.usize > maxSize)
	{
		why = "archivo demasiado grande para leerlo a memoria";
		return false;
	}

	const std::uint64_t avail = idx.cdOffset > en.pos ? idx.cdOffset - en.pos : 0;
	const std::uint64_t want = 30 + en.name.size() + 512 + en.csize; // lo normal: cabecera + un extra chico + datos
	const std::uint64_t first = std::min(want, avail);
	if (first < 30)
	{
		why = "cabecera local fuera del zip";
		return false;
	}
	std::vector<std::uint8_t> buf(static_cast<std::size_t>(first));
	if (!src.Read(en.pos, buf.data(), buf.size()))
	{
		why = "no se pudo leer el archivo del zip";
		return false;
	}
	if (rd32(buf.data()) != 0x04034b50u)
	{
		why = "cabecera local invalida";
		return false;
	}
	const std::uint64_t dataOff = 30 + rd16(&buf[26]) + rd16(&buf[28]);
	if (dataOff + en.csize > avail)
	{
		why = "datos fuera del zip";
		return false;
	}
	if (dataOff + en.csize > buf.size())
	{
		buf.resize(static_cast<std::size_t>(dataOff + en.csize)); // el extra era grande: leer exacto
		if (!src.Read(en.pos, buf.data(), buf.size()))
		{
			why = "no se pudo leer el archivo del zip";
			return false;
		}
	}
	const std::uint8_t* d = buf.data() + dataOff;

	if (en.method == 0)
	{
		out.assign(reinterpret_cast<const char*>(d), static_cast<std::size_t>(en.csize));
	}
	else if (en.usize > 0)
	{
		out.assign(static_cast<std::size_t>(en.usize), '\0');
		z_stream z;
		std::memset(&z, 0, sizeof(z));
		if (inflateInit2(&z, -MAX_WBITS) != Z_OK)
		{
			why = "zlib no inicio";
			return false;
		}
		z.next_in = const_cast<Bytef*>(d);
		z.avail_in = static_cast<uInt>(en.csize);
		z.next_out = reinterpret_cast<Bytef*>(&out[0]);
		z.avail_out = static_cast<uInt>(en.usize);
		const int r = inflate(&z, Z_FINISH);
		const bool ok = (r == Z_STREAM_END && z.total_out == en.usize);
		inflateEnd(&z);
		if (!ok)
		{
			why = "datos comprimidos invalidos";
			return false;
		}
	}
	const uLong crc = crc32(0L, reinterpret_cast<const Bytef*>(out.data()), static_cast<uInt>(out.size()));
	if (static_cast<std::uint32_t>(crc) != en.crc || out.size() != en.usize)
	{
		why = "CRC o tamano no coinciden";
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// Plan: que archivo del zip va a que ruta de la SD
// ---------------------------------------------------------------------------
struct Plan
{
	// posicion en Index::entries (ordenado = por posicion en el zip) -> destinos.
	// Un mismo archivo del zip puede ir a varias rutas.
	std::map<std::size_t, std::vector<std::string>> targets;

	void add(std::size_t entry, std::string dest) { targets[entry].push_back(std::move(dest)); }
	bool empty() const { return targets.empty(); }

	// bytes que va a ocupar en la SD (cuenta cada destino)
	std::uint64_t uncompressedBytes(const Index& idx) const
	{
		std::uint64_t n = 0;
		for (const auto& kv : targets)
			n += idx.entries[kv.first].usize * kv.second.size();
		return n;
	}
};

// ---------------------------------------------------------------------------
// Opciones, estadisticas y resultado
// ---------------------------------------------------------------------------
enum class Result
{
	Ok,
	Cancelled,
	Network, // se cortaron los reintentos / el servidor dejo de dar rangos
	Data,    // CRC, tamano o formato incorrectos
	Disk,    // no se pudo crear/escribir/cerrar un archivo
};

struct Stats
{
	std::uint64_t files = 0;    // archivos escritos
	std::uint64_t bytes = 0;    // bytes descomprimidos escritos
	std::uint64_t netBytes = 0; // bytes recibidos por la red
	double seconds = 0;         // tiempo total (red, descomprimir y escribir van a la vez)
	double inflateMs = 0;       // hilo de descomprimir: tiempo realmente descomprimiendo
	double openMs = 0;          // hilo de escritura: crear/abrir archivos
	double writeMs = 0;         // hilo de escritura: escribir
	double closeMs = 0;         // hilo de escritura: cerrar
	int retries = 0;            // reconexiones
	int maxConns = 0;           // conexiones activas maximas vistas
	double connSec = 0;         // suma de (conexiones activas x segundos)
	double workSec = 0;         // segundos medidos (base del promedio)
};

struct Options
{
	std::size_t netQueueBytes = 12u << 20;  // cola entre la red y el hilo que descomprime
	std::size_t diskQueueBytes = 8u << 20;  // cola entre el que descomprime y el que escribe
	int maxRetries = 3;                     // reconexiones ante un corte de red
	int retryDelayMs = 1000;                // espera antes de cada reintento (se multiplica por el intento)

	// Se llama desde el hilo que llamo a run(), con 0.0 a 1.0
	std::function<void(double)> progress;
	// Abre/crea el archivo destino y devuelve el descriptor (o -1). Por defecto
	// open(O_CREAT|O_TRUNC); la consola pasa la version que anota los archivos
	// NUEVOS para poder deshacerlos si el usuario cancela.
	std::function<int(const std::string&)> openForWrite;
	// Crea la carpeta (y las de arriba). Se llama una vez por carpeta.
	std::function<void(const std::string&)> makeDir;
};

namespace detail {

using Clock = std::chrono::steady_clock;

inline double msSince(Clock::time_point t0)
{
	return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

inline std::string parentDir(const std::string& path)
{
	const auto pos = path.find_last_of('/');
	return pos == std::string::npos ? std::string() : path.substr(0, pos);
}

// mkdir recursivo simple, para cuando el que llama no da makeDir (pruebas)
inline void defaultMakeDir(const std::string& dir)
{
	for (std::size_t i = 1; i <= dir.size(); ++i)
	{
		if (i == dir.size() || dir[i] == '/')
		{
			const std::string part = dir.substr(0, i);
			struct stat st = {};
			if (stat(part.c_str(), &st) != 0)
				mkdir(part.c_str(), 0777);
		}
	}
}

inline int defaultOpenForWrite(const std::string& path)
{
	return open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
}

// Cola acotada por bytes: el que produce se bloquea cuando esta llena.
template <class T>
class BoundedQueue
{
public:
	explicit BoundedQueue(std::size_t capBytes) : cap_(capBytes) {}

	// false si la cola esta cerrada. `idle` se llama cada ~20 ms mientras espera
	// lugar (para que el hilo que produce pueda seguir atendiendo la interfaz).
	bool push(T&& item, std::size_t weight, const std::function<void()>& idle = nullptr)
	{
		std::unique_lock<std::mutex> lk(m_);
		while (!closed_ && bytes_ > 0 && bytes_ + weight > cap_)
		{
			spaceCv_.wait_for(lk, std::chrono::milliseconds(20));
			if (idle)
			{
				lk.unlock();
				idle();
				lk.lock();
			}
		}
		if (closed_)
			return false;
		q_.emplace_back(std::move(item), weight);
		bytes_ += weight;
		lk.unlock();
		itemCv_.notify_one();
		return true;
	}

	// false cuando la cola esta cerrada Y vacia
	bool pop(T& out)
	{
		std::unique_lock<std::mutex> lk(m_);
		itemCv_.wait(lk, [this] { return !q_.empty() || closed_; });
		if (q_.empty())
			return false;
		out = std::move(q_.front().first);
		bytes_ -= q_.front().second;
		q_.pop_front();
		lk.unlock();
		spaceCv_.notify_all();
		return true;
	}

	// ya no se aceptan mas; lo que quedo se puede seguir sacando
	void close()
	{
		{
			std::lock_guard<std::mutex> lk(m_);
			closed_ = true;
		}
		itemCv_.notify_all();
		spaceCv_.notify_all();
	}

private:
	std::size_t cap_;
	std::mutex m_;
	std::condition_variable itemCv_, spaceCv_;
	std::deque<std::pair<T, std::size_t>> q_;
	std::size_t bytes_ = 0;
	bool closed_ = false;
};

// ---------------------------------------------------------------------------
// Hilo de escritura: crea, escribe y cierra los archivos, en orden. Mientras
// tanto el hilo que descomprime sigue con el siguiente archivo.
// ---------------------------------------------------------------------------
class DiskWriter
{
public:
	explicit DiskWriter(const Options& opt)
	    : open_(opt.openForWrite ? opt.openForWrite : std::function<int(const std::string&)>(defaultOpenForWrite)),
	      makeDir_(opt.makeDir ? opt.makeDir : std::function<void(const std::string&)>(defaultMakeDir)),
	      queue_(opt.diskQueueBytes),
	      th_([this] { loop(); })
	{
	}

	~DiskWriter() { finish(); }

	DiskWriter(const DiskWriter&) = delete;
	DiskWriter& operator=(const DiskWriter&) = delete;

	// Los cuatro devuelven false si el hilo de escritura ya fallo.
	bool open(const std::vector<std::string>* dests) { return submit(Op{Kind::Open, dests, {}}, 64); }
	bool write(std::vector<std::uint8_t>&& data)
	{
		const std::size_t n = data.size() + 64;
		return submit(Op{Kind::Data, nullptr, std::move(data)}, n);
	}
	bool close() { return submit(Op{Kind::Close, nullptr, {}}, 64); }
	bool abort() { return submit(Op{Kind::Abort, nullptr, {}}, 64); }

	// espera a que se escriba todo lo pendiente y detiene el hilo
	void finish()
	{
		queue_.close();
		if (th_.joinable())
			th_.join();
	}

	bool failed() const { return failed_.load(); }
	// tiempos: solo validos despues de finish()
	double openMs() const { return openMs_; }
	double writeMs() const { return writeMs_; }
	double closeMs() const { return closeMs_; }

private:
	enum class Kind { Open, Data, Close, Abort };
	struct Op
	{
		Kind kind;
		const std::vector<std::string>* dests;
		std::vector<std::uint8_t> data;
	};

	bool submit(Op&& op, std::size_t weight)
	{
		if (failed_.load())
			return false;
		queue_.push(std::move(op), weight);
		return !failed_.load();
	}

	void closeAll(bool checkErrors)
	{
		for (int fd : fds_)
		{
			if (::close(fd) != 0 && checkErrors)
				failed_ = true;
		}
		fds_.clear();
	}

	void loop()
	{
		libget_pin_thread_to_core(LIBGET_CORE_DISK_WRITER);
		Op op;
		while (queue_.pop(op))
		{
			if (failed_.load())
			{
				// ya fallo: se descarta todo lo que quede (sin bloquear a nadie)
				if (op.kind == Kind::Open || op.kind == Kind::Close || op.kind == Kind::Abort)
					closeAll(false);
				continue;
			}
			switch (op.kind)
			{
			case Kind::Open:
			{
				const auto t0 = Clock::now();
				closeAll(false);
				for (const std::string& dest : *op.dests)
				{
					const std::string dir = parentDir(dest);
					if (!dir.empty() && madeDirs_.insert(dir).second)
						makeDir_(dir);
					const int fd = open_(dest);
					if (fd < 0)
					{
						std::printf("--> ERROR: no se pudo crear %s (errno %d)\n", dest.c_str(), errno);
						failed_ = true;
						closeAll(false);
						break;
					}
					fds_.push_back(fd);
				}
				openMs_ += msSince(t0);
				break;
			}
			case Kind::Data:
			{
				const auto t0 = Clock::now();
				for (int fd : fds_)
				{
					std::size_t off = 0;
					while (off < op.data.size())
					{
						const ssize_t w = ::write(fd, op.data.data() + off, op.data.size() - off);
						if (w <= 0)
						{
							std::printf("--> ERROR: fallo al escribir (errno %d)\n", errno);
							failed_ = true;
							break;
						}
						off += static_cast<std::size_t>(w);
					}
					if (failed_.load())
						break;
				}
				writeMs_ += msSince(t0);
				if (failed_.load())
					closeAll(false);
				break;
			}
			case Kind::Close:
			{
				const auto t0 = Clock::now();
				closeAll(true);
				closeMs_ += msSince(t0);
				break;
			}
			case Kind::Abort:
				closeAll(false);
				break;
			}
		}
		closeAll(false);
	}

	std::function<int(const std::string&)> open_;
	std::function<void(const std::string&)> makeDir_;
	BoundedQueue<Op> queue_;
	std::vector<int> fds_;
	std::unordered_set<std::string> madeDirs_;
	std::atomic<bool> failed_{false};
	double openMs_ = 0, writeMs_ = 0, closeMs_ = 0;
	std::thread th_; // al final: arranca cuando ya existe todo lo demas
};

// ---------------------------------------------------------------------------
// Autómata que recibe los bytes del zip en orden, y descomprime cada archivo
// del plan hacia el hilo de escritura. Se usa desde UN solo hilo.
// ---------------------------------------------------------------------------
struct Target
{
	const Entry* entry;
	const std::vector<std::string>* dests;
};

class Extractor
{
public:
	Extractor(const std::vector<Target>& targets, std::size_t firstTarget, std::uint64_t startAbs, DiskWriter& dw)
	    : tg_(targets), t_(firstTarget), abs_(startAbs), dw_(dw)
	{
	}

	~Extractor()
	{
		if (inflating_)
			inflateEnd(&zs_);
	}

	Extractor(const Extractor&) = delete;
	Extractor& operator=(const Extractor&) = delete;

	// false si hubo un error (ver result() y why())
	bool feed(const std::uint8_t* d, std::size_t n)
	{
		while (n > 0)
		{
			if (t_ >= tg_.size())
			{
				abs_ += n; // sobra algo al final: no hace falta
				return true;
			}
			const Entry& e = *tg_[t_].entry;
			switch (st_)
			{
			case State::Gap:
			{
				if (abs_ > e.pos)
					return fail(Result::Data, "posicion del archivo ya pasada");
				const std::size_t k = static_cast<std::size_t>(std::min<std::uint64_t>(e.pos - abs_, n));
				abs_ += k;
				d += k;
				n -= k;
				if (abs_ == e.pos)
				{
					st_ = State::Header;
					hdr_.clear();
				}
				break;
			}
			case State::Header:
			{
				const std::size_t k = std::min<std::size_t>(30 - hdr_.size(), n);
				hdr_.insert(hdr_.end(), d, d + k);
				abs_ += k;
				d += k;
				n -= k;
				if (hdr_.size() == 30)
				{
					if (rd32(hdr_.data()) != 0x04034b50u)
						return fail(Result::Data, "cabecera local invalida");
					if (rd16(hdr_.data() + 8) != e.method)
						return fail(Result::Data, "el metodo de compresion no coincide");
					skip_ = static_cast<std::uint64_t>(rd16(hdr_.data() + 26)) + rd16(hdr_.data() + 28);
					st_ = State::Skip;
				}
				break;
			}
			case State::Skip:
			{
				const std::size_t k = static_cast<std::size_t>(std::min<std::uint64_t>(skip_, n));
				skip_ -= k;
				abs_ += k;
				d += k;
				n -= k;
				if (skip_ == 0 && !begin(tg_[t_]))
					return false;
				break;
			}
			case State::Data:
			{
				const std::size_t k = static_cast<std::size_t>(std::min<std::uint64_t>(remain_, n));
				if (!body(e, d, k))
					return false;
				remain_ -= k;
				abs_ += k;
				d += k;
				n -= k;
				if (remain_ == 0 && !finishEntry(e))
					return false;
				break;
			}
			}
		}
		return true;
	}

	// Se acabo la entrada (bien o por un corte): lo que quedo a medias se cierra.
	void endOfInput()
	{
		if (st_ == State::Data)
		{
			if (inflating_)
			{
				inflateEnd(&zs_);
				inflating_ = false;
			}
			dw_.abort();
		}
		st_ = State::Gap;
		hdr_.clear();
		skip_ = 0;
		remain_ = 0;
	}

	bool allDone() const { return t_ >= tg_.size(); }
	std::size_t nextTarget() const { return t_; }
	std::uint64_t absolute() const { return abs_; }
	Result result() const { return result_; }
	const std::string& why() const { return why_; }
	std::uint64_t files() const { return files_; }
	std::uint64_t bytes() const { return bytes_; }
	double inflateMs() const { return inflateMs_; }

private:
	enum class State { Gap, Header, Skip, Data };

	static constexpr std::size_t kBlock = 512 * 1024;

	bool fail(Result r, const char* why)
	{
		if (result_ == Result::Ok)
		{
			result_ = r;
			why_ = why;
			std::printf("--> ERROR (zip directo): %s\n", why);
		}
		if (st_ == State::Data)
		{
			if (inflating_)
			{
				inflateEnd(&zs_);
				inflating_ = false;
			}
			dw_.abort();
		}
		return false;
	}

	bool begin(const Target& tg)
	{
		const Entry& e = *tg.entry;
		crc_ = static_cast<std::uint32_t>(crc32(0L, Z_NULL, 0));
		written_ = 0;
		remain_ = e.csize;
		if (!dw_.open(tg.dests))
			return fail(Result::Disk, "no se pudo crear el archivo");
		if (e.method == 8)
		{
			std::memset(&zs_, 0, sizeof(zs_));
			if (inflateInit2(&zs_, -MAX_WBITS) != Z_OK)
				return fail(Result::Data, "zlib no inicio");
			inflating_ = true;
			ended_ = false;
		}
		st_ = State::Data;
		return remain_ > 0 || finishEntry(e);
	}

	// un bloque ya descomprimido: CRC y a escribir
	bool emit(const Entry& e, std::vector<std::uint8_t>&& blk, std::size_t produced)
	{
		if (produced == 0)
			return true;
		blk.resize(produced);
		crc_ = static_cast<std::uint32_t>(crc32(crc_, blk.data(), static_cast<uInt>(blk.size())));
		written_ += produced;
		if (written_ > e.usize)
			return fail(Result::Data, "el archivo trae mas datos de los esperados");
		if (!dw_.write(std::move(blk)))
			return fail(Result::Disk, "fallo la escritura");
		return true;
	}

	std::size_t blockSizeFor(const Entry& e) const
	{
		const std::uint64_t want = e.usize ? e.usize : 1;
		return static_cast<std::size_t>(std::min<std::uint64_t>(std::max<std::uint64_t>(want, 4096), kBlock));
	}

	bool body(const Entry& e, const std::uint8_t* d, std::size_t k)
	{
		if (k == 0)
			return true;
		if (e.method == 0)
			return emit(e, std::vector<std::uint8_t>(d, d + k), k);

		// deflate: se descomprime a bloques hasta agotar la entrada
		zs_.next_in = const_cast<Bytef*>(d);
		zs_.avail_in = static_cast<uInt>(k);
		while (!ended_)
		{
			std::vector<std::uint8_t> blk(blockSizeFor(e));
			zs_.next_out = blk.data();
			zs_.avail_out = static_cast<uInt>(blk.size());
			const auto t0 = Clock::now();
			const int r = inflate(&zs_, Z_NO_FLUSH);
			inflateMs_ += msSince(t0);
			const std::size_t produced = blk.size() - zs_.avail_out;
			if (r == Z_STREAM_END)
				ended_ = true;
			else if (r != Z_OK && r != Z_BUF_ERROR)
				return fail(Result::Data, "datos comprimidos invalidos");
			if (!emit(e, std::move(blk), produced))
				return false;
			if (zs_.avail_out != 0)
				break; // la salida no se lleno: ya se uso toda la entrada
		}
		return true;
	}

	bool finishEntry(const Entry& e)
	{
		if (inflating_)
		{
			// la entrada llego completa: se vacia lo que zlib tenga pendiente
			zs_.avail_in = 0;
			while (!ended_)
			{
				std::vector<std::uint8_t> blk(blockSizeFor(e));
				zs_.next_out = blk.data();
				zs_.avail_out = static_cast<uInt>(blk.size());
				const auto t0 = Clock::now();
				const int r = inflate(&zs_, Z_FINISH);
				inflateMs_ += msSince(t0);
				const std::size_t produced = blk.size() - zs_.avail_out;
				if (r == Z_STREAM_END)
					ended_ = true;
				else if (r == Z_BUF_ERROR && produced == 0)
					return fail(Result::Data, "datos comprimidos incompletos");
				else if (r != Z_OK && r != Z_BUF_ERROR)
					return fail(Result::Data, "datos comprimidos invalidos");
				if (!emit(e, std::move(blk), produced))
					return false;
			}
			inflateEnd(&zs_);
			inflating_ = false;
		}
		if (written_ != e.usize)
			return fail(Result::Data, "el tamano del archivo no coincide");
		if (crc_ != e.crc)
			return fail(Result::Data, "el CRC del archivo no coincide");
		if (!dw_.close())
			return fail(Result::Disk, "fallo al cerrar el archivo");
		++files_;
		bytes_ += written_;
		++t_;
		st_ = State::Gap;
		return true;
	}

	const std::vector<Target>& tg_;
	std::size_t t_;
	std::uint64_t abs_;
	DiskWriter& dw_;

	State st_ = State::Gap;
	std::vector<std::uint8_t> hdr_;
	std::uint64_t skip_ = 0, remain_ = 0, written_ = 0;
	std::uint32_t crc_ = 0;
	z_stream zs_{};
	bool inflating_ = false;
	bool ended_ = false;

	Result result_ = Result::Ok;
	std::string why_;
	std::uint64_t files_ = 0, bytes_ = 0;
	double inflateMs_ = 0;
};

// Cosas que solo toca el hilo que llama a run(): progreso, cancelacion, medidor.
struct Pump
{
	const Options* opt = nullptr;
	nspinstall::ByteSource* src = nullptr;
	const std::atomic<std::uint64_t>* consumedAbs = nullptr;
	Stats* stats = nullptr;
	std::uint64_t firstPos = 0, span = 1;
	const std::uint64_t* delivered = nullptr;
	double maxProgress = 0;
	Clock::time_point last{};

	void operator()()
	{
		const auto now = Clock::now();
		if (last != Clock::time_point{} && now - last < std::chrono::milliseconds(50))
			return;
		const double dt = last == Clock::time_point{} ? 0.0 : std::chrono::duration<double>(now - last).count();
		last = now;

		libget_poll(); // el usuario puede cancelar (B 5 s) aunque la red este quieta

		if (opt && opt->progress)
		{
			const std::uint64_t c = consumedAbs->load();
			double p = c > firstPos ? static_cast<double>(c - firstPos) / static_cast<double>(span) : 0.0;
			if (p > 1.0)
				p = 1.0;
			maxProgress = std::max(maxProgress, p);
			opt->progress(maxProgress);
		}

		std::uint64_t net = src ? src->BytesReceived() : 0;
		if (net == 0 && delivered)
			net = *delivered;
		const int conns = src ? src->ActiveConnections() : 0;
		g_libget_net_bytes.store(net, std::memory_order_relaxed);
		g_libget_net_conns.store(conns, std::memory_order_relaxed);
		if (stats && dt > 0 && dt < 5.0)
		{
			stats->connSec += dt * conns;
			stats->workSec += dt;
			stats->maxConns = std::max(stats->maxConns, conns);
		}
	}
};

struct Attempt
{
	Result res = Result::Ok;
	std::size_t next = 0; // primer archivo sin terminar
	std::string why;
};

inline Attempt runAttempt(nspinstall::ByteSource& src, const std::vector<Target>& tg, std::size_t startT,
                          std::uint64_t endAbs, const Options& opt, Stats& st, Pump& pump, std::uint64_t& delivered,
                          std::atomic<std::uint64_t>& consumedAbs)
{
	Attempt at;
	const std::uint64_t startAbs = tg[startT].entry->pos;

	DiskWriter dw(opt);
	Extractor ex(tg, startT, startAbs, dw);
	BoundedQueue<std::vector<std::uint8_t>> q(opt.netQueueBytes);
	std::atomic<bool> stop{false};
	consumedAbs.store(startAbs);

	// hilo que descomprime: saca de la cola y alimenta el automata
	std::thread worker([&] {
		libget_pin_thread_to_core(LIBGET_CORE_DECOMPRESS);
		std::vector<std::uint8_t> blk;
		while (q.pop(blk))
		{
			if (stop.load())
				continue; // hubo un error o se cancelo: se vacia la cola sin hacer nada
			if (libget_cancelled())
			{
				stop = true;
				continue;
			}
			if (!ex.feed(blk.data(), blk.size()))
			{
				stop = true;
				continue;
			}
			consumedAbs.store(ex.absolute());
		}
	});

	const bool streamOk = src.ReadRange(startAbs, endAbs - startAbs, [&](const void* d, std::size_t n) -> bool {
		if (stop.load() || libget_cancelled())
			return false;
		const auto* p = static_cast<const std::uint8_t*>(d);
		delivered += n;
		if (!q.push(std::vector<std::uint8_t>(p, p + n), n, [&] { pump(); }))
			return false;
		pump();
		return !(stop.load() || libget_cancelled());
	});

	q.close();
	worker.join();
	ex.endOfInput();
	dw.finish();

	st.files += ex.files();
	st.bytes += ex.bytes();
	st.inflateMs += ex.inflateMs();
	st.openMs += dw.openMs();
	st.writeMs += dw.writeMs();
	st.closeMs += dw.closeMs();
	at.next = ex.nextTarget();

	if (libget_cancelled())
		at.res = Result::Cancelled;
	else if (ex.result() != Result::Ok)
	{
		at.res = ex.result();
		at.why = ex.why();
	}
	else if (dw.failed())
	{
		at.res = Result::Disk;
		at.why = "fallo el hilo de escritura";
	}
	else if (!streamOk || !ex.allDone())
	{
		at.res = Result::Network;
		at.why = streamOk ? "el servidor termino antes de tiempo" : "se corto la descarga";
	}
	return at;
}

} // namespace detail

// ---------------------------------------------------------------------------
// run(): baja e instala todo el plan. `why` explica el fallo (para el registro).
// ---------------------------------------------------------------------------
inline Result run(nspinstall::ByteSource& src, const Index& idx, const Plan& plan, const Options& opt, Stats& st,
                  std::string& why)
{
	using namespace detail;
	why.clear();

	std::vector<Target> tg;
	tg.reserve(plan.targets.size());
	for (const auto& kv : plan.targets)
	{
		if (kv.first >= idx.entries.size() || kv.second.empty())
		{
			why = "plan invalido";
			return Result::Data;
		}
		tg.push_back({&idx.entries[kv.first], &kv.second});
	}
	if (tg.empty())
		return Result::Ok;

	// Del primer archivo a instalar hasta donde termina el ultimo (el directorio
	// central del final no hace falta bajarlo otra vez).
	const std::size_t lastIdx = plan.targets.rbegin()->first;
	const Entry& lastEntry = idx.entries[lastIdx];
	std::uint64_t endAbs = (lastIdx + 1 < idx.entries.size()) ? idx.entries[lastIdx + 1].pos : idx.cdOffset;
	if (endAbs < lastEntry.pos + 30 + lastEntry.name.size() + lastEntry.csize)
		endAbs = idx.cdOffset;

	const std::uint64_t firstPos = tg.front().entry->pos;
	std::atomic<std::uint64_t> consumedAbs{firstPos};
	std::uint64_t delivered = 0;

	Pump pump;
	pump.opt = &opt;
	pump.src = &src;
	pump.consumedAbs = &consumedAbs;
	pump.stats = &st;
	pump.firstPos = firstPos;
	pump.span = std::max<std::uint64_t>(1, endAbs - firstPos);
	pump.delivered = &delivered;

	struct TickGuard
	{
		nspinstall::ByteSource& s;
		~TickGuard() { s.SetTick(nullptr); }
	} tickGuard{src};
	src.SetTick([&pump] { pump(); });

	const std::uint64_t netStart = src.BytesReceived();
	const auto t0 = Clock::now();
	std::size_t startT = 0;
	int attempt = 0;
	Result res = Result::Ok;

	for (;;)
	{
		const Attempt at = runAttempt(src, tg, startT, endAbs, opt, st, pump, delivered, consumedAbs);
		res = at.res;
		why = at.why;
		if (res != Result::Network)
			break;

		// Corte de red: se reanuda desde el inicio del archivo en curso.
		// Si hubo avance (se terminaron archivos) el contador vuelve a 0: el limite es de
		// cortes SEGUIDOS sin avanzar, no de cortes en toda la descarga.
		if (at.next > startT)
			attempt = 0;
		if (++attempt > opt.maxRetries)
			break;
		std::printf("--> Zip directo: %s, reintento %d/%d desde el archivo %zu de %zu\n", at.why.c_str(), attempt,
		            opt.maxRetries, at.next + 1, tg.size());
		st.retries++;
		startT = at.next;
		const int waitMs = opt.retryDelayMs * attempt;
		for (int waited = 0; waited < waitMs && !libget_cancelled(); waited += 50)
		{
			pump();
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		if (libget_cancelled())
		{
			res = Result::Cancelled;
			break;
		}
	}

	st.seconds += std::chrono::duration<double>(Clock::now() - t0).count();
	std::uint64_t net = src.BytesReceived();
	net = net >= netStart ? net - netStart : 0;
	st.netBytes += net ? net : delivered;

	if (res == Result::Ok && opt.progress)
		opt.progress(1.0);
	return res;
}

} // namespace zipdirect
