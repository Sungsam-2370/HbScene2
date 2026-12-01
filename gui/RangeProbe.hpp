#pragma once

// ---------------------------------------------------------------------------
// Averigua (en segundo plano) si el servidor de un zip admite descarga por rangos,
// o sea, si ese componente se podra instalar en modo directo (sin guardar el zip).
// Sirve para que el detalle del componente muestre el espacio correcto ANTES de
// instalar. La decision real se vuelve a tomar al instalar (Package::installDirect).
//
// El resultado se guarda por URL del zip: un "Si" se recuerda toda la sesion; un "No" solo
// unos segundos (un fallo puntual no debe marcar los demas componentes). "Recargar lista"
// limpia todo con rangeprobe::clearCache().
// Todo en este header (sin .cpp) para no tocar el Makefile.
//
// IMPORTANTE: todo corre en el hilo principal, SIN hilos propios: las consultas son
// peticiones curl no bloqueantes (curl_multi) que avanzan con rangeprobe::tick(), que se
// llama en cada cuadro de la pantalla de detalles. (Una version anterior usaba un hilo
// aparte y cerraba la app al abrir un componente en la consola.)
// ---------------------------------------------------------------------------

#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#if defined(SWITCH) && !defined(NETWORK_MOCK)
#define HBS_RANGE_PROBE 1
#include <curl/curl.h>
#include <strings.h>
#include "../libs/get/src/Utils.hpp" // setPlatformCurlFlags()
#include "../libs/get/src/ZipDirecto.hpp"
#else
#define HBS_RANGE_PROBE 0
#endif

namespace rangeprobe {

enum State { Unknown = 0, Yes = 1, No = 2 };

struct Shared
{
	std::atomic<int> state{Unknown};
	std::atomic<unsigned long long> size{0};  // solo startSize(): bytes del archivo remoto (0 = no se supo)
	std::atomic<unsigned long long> usize{0}; // solo startSize(): bytes que ocupan los archivos ya extraidos (0 = no se supo)
	std::atomic<bool> range{false};           // solo startSize(): el servidor admite rangos (se puede instalar directo)
};

// "https://host" de una URL (clave del cache de start())
inline std::string hostKey(const std::string& url)
{
	size_t s = url.find("://");
	size_t e = url.find('/', s == std::string::npos ? 0 : s + 3);
	return url.substr(0, e);
}

#if HBS_RANGE_PROBE

namespace detail {

constexpr unsigned long long kTailBytes = 1024ull * 1024; // cola del zip que se pide para leer su indice

// ByteSource sobre un trozo ya descargado (la cola del zip): lo que no este dentro, falla.
struct BufferSource : nspinstall::ByteSource
{
	std::string buf;
	unsigned long long base = 0;
	bool Read(std::uint64_t off, void* b, std::size_t len) override
	{
		if (off < base || off + len > base + buf.size())
			return false;
		memcpy(b, buf.data() + (off - base), len);
		return true;
	}
	bool ReadRange(std::uint64_t off, std::uint64_t size, const WriteFn& w) override
	{
		if (off < base || off + size > base + buf.size())
			return false;
		return size == 0 || w(buf.data() + (off - base), (std::size_t)size);
	}
};

enum Phase { PROBE, TAIL, HEAD };

struct Job
{
	CURL* easy = nullptr;
	curl_slist* hdrs = nullptr;
	std::shared_ptr<Shared> sh;
	std::string url, key;
	bool wantSize = false;
	Phase phase = PROBE;
	unsigned long long total = 0;
	std::string headers, body;
};

struct Info
{
	unsigned long long size, usize;
	bool range;
};

struct State_
{
	CURLM* multi = nullptr;
	std::vector<std::unique_ptr<Job>> jobs;
	std::map<std::string, std::pair<int, std::chrono::steady_clock::time_point>> probeCache; // start(): url del zip -> (State, cuando)
	std::map<std::string, Info> sizeCache;   // startSize(): url -> datos
};

inline State_& st()
{
	static State_ s;
	return s;
}

inline size_t onHeader(char* p, size_t sz, size_t n, void* ud)
{
	static_cast<Job*>(ud)->headers.append(p, sz * n);
	return sz * n;
}

inline size_t onBody(char* p, size_t sz, size_t n, void* ud)
{
	Job* j = static_cast<Job*>(ud);
	if (j->phase == PROBE || j->phase == HEAD)
		return sz * n; // el cuerpo no importa
	if (j->body.size() + sz * n > kTailBytes + 4096)
		return 0; // mas de lo pedido: se corta
	j->body.append(p, sz * n);
	return sz * n;
}

// "bytes 0-0/12345" en las cabeceras -> 12345 (0 si no esta)
inline unsigned long long contentRangeTotal(const std::string& headers)
{
	size_t pos = 0;
	while (pos < headers.size())
	{
		size_t e = headers.find('\n', pos);
		if (e == std::string::npos)
			e = headers.size();
		if (e - pos > 14 && strncasecmp(headers.c_str() + pos, "content-range:", 14) == 0)
		{
			size_t slash = headers.find('/', pos + 14);
			if (slash != std::string::npos && slash < e)
				return strtoull(headers.c_str() + slash + 1, nullptr, 10);
		}
		pos = e + 1;
	}
	return 0;
}

inline bool begin(Job& j, Phase ph, const char* range)
{
	if (j.easy)
	{
		curl_multi_remove_handle(st().multi, j.easy);
		curl_easy_cleanup(j.easy);
	}
	j.phase = ph;
	j.headers.clear();
	j.body.clear();
	j.easy = curl_easy_init();
	if (!j.easy)
		return false;
	setPlatformCurlFlags(j.easy);
	curl_easy_setopt(j.easy, CURLOPT_URL, j.url.c_str());
	curl_easy_setopt(j.easy, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(j.easy, CURLOPT_HEADERFUNCTION, &onHeader);
	curl_easy_setopt(j.easy, CURLOPT_HEADERDATA, &j);
	curl_easy_setopt(j.easy, CURLOPT_WRITEFUNCTION, &onBody);
	curl_easy_setopt(j.easy, CURLOPT_WRITEDATA, &j);
	curl_easy_setopt(j.easy, CURLOPT_CONNECTTIMEOUT, 8L);
	curl_easy_setopt(j.easy, CURLOPT_TIMEOUT, 20L);
	if (ph == HEAD)
		curl_easy_setopt(j.easy, CURLOPT_NOBODY, 1L);
	else
		curl_easy_setopt(j.easy, CURLOPT_RANGE, range);
	curl_multi_add_handle(st().multi, j.easy);
	return true;
}

inline void finish(Job& j, bool ok)
{
	Shared& sh = *j.sh;
	if (j.wantSize)
	{
		if (ok && sh.size.load() > 0)
			st().sizeCache[j.url] = Info{sh.size.load(), sh.usize.load(), sh.range.load()};
		sh.state = (ok && sh.size.load() > 0) ? Yes : No;
	}
	else
	{
		const int res = ok ? Yes : No;
		st().probeCache[j.key] = {res, std::chrono::steady_clock::now()};
		sh.state = res;
	}
}

// una peticion termino: se pasa a la fase siguiente o se da el resultado
inline void advance(Job& j, CURLcode rc)
{
	long code = 0;
	curl_off_t length = 0;
	if (rc == CURLE_OK)
	{
		curl_easy_getinfo(j.easy, CURLINFO_RESPONSE_CODE, &code);
		curl_easy_getinfo(j.easy, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
	}

	if (j.phase == PROBE)
	{
		const unsigned long long total = (rc == CURLE_OK && code == 206) ? contentRangeTotal(j.headers) : 0;
		if (total == 0)
		{
			// sin rangos. Para el tamano se intenta al menos una consulta de cabeceras
			if (j.wantSize && begin(j, HEAD, nullptr))
				return;
			finish(j, false);
			return;
		}
		j.total = total;
		j.sh->size = total;
		j.sh->range = true;
		if (!j.wantSize)
		{
			finish(j, true);
			return;
		}
		// con rangos: se pide la cola del zip para leer su indice y saber lo que ocupara extraido
		const unsigned long long n = total < kTailBytes ? total : kTailBytes;
		std::string r = std::to_string(total - n) + "-" + std::to_string(total - 1);
		if (!begin(j, TAIL, r.c_str()))
			finish(j, true); // al menos se sabe que admite rangos y cuanto pesa
		return;
	}

	if (j.phase == TAIL)
	{
		if (rc == CURLE_OK && code == 206 && !j.body.empty())
		{
			BufferSource bs;
			bs.base = j.total - j.body.size();
			bs.buf = std::move(j.body);
			zipdirect::Index idx;
			if (zipdirect::readIndex(bs, j.total, idx))
			{
				unsigned long long total = 0;
				for (const auto& e : idx.entries)
					if (!e.isDir())
						total += e.usize;
				j.sh->usize = total;
			}
		}
		finish(j, true);
		return;
	}

	// HEAD: solo el tamano aproximado del archivo, sin rangos
	if (rc == CURLE_OK && code == 200 && length > 0)
	{
		j.sh->size = (unsigned long long)length;
		j.sh->range = false;
		finish(j, true);
	}
	else
		finish(j, false);
}

inline std::shared_ptr<Shared> launch(const std::string& url, bool wantSize, const std::string& key)
{
	auto sh = std::make_shared<Shared>();
	if (url.empty())
	{
		sh->state = No;
		return sh;
	}
	if (!st().multi)
		st().multi = curl_multi_init();
	if (!st().multi)
	{
		sh->state = No;
		return sh;
	}
	auto j = std::make_unique<Job>();
	j->sh = sh;
	j->url = url;
	j->key = key;
	j->wantSize = wantSize;
	if (!begin(*j, PROBE, "0-0"))
	{
		sh->state = No;
		return sh;
	}
	st().jobs.push_back(std::move(j));
	return sh;
}

} // namespace detail

// Avanza las consultas pendientes (no bloquea). Llamar en cada cuadro de la pantalla.
inline void tick()
{
	auto& s = detail::st();
	if (s.jobs.empty() || !s.multi)
		return;

	int running = 0;
	curl_multi_perform(s.multi, &running);

	int left = 0;
	while (CURLMsg* m = curl_multi_info_read(s.multi, &left))
	{
		if (m->msg != CURLMSG_DONE)
			continue;
		for (size_t i = 0; i < s.jobs.size(); i++)
		{
			detail::Job& j = *s.jobs[i];
			if (j.easy != m->easy_handle)
				continue;
			const CURLcode rc = m->data.result;
			const bool before = j.sh->state.load() == Unknown;
			detail::advance(j, rc); // puede cambiar j.easy (siguiente fase)
			if (before && j.sh->state.load() != Unknown)
			{
				// termino: se libera todo
				if (j.easy)
				{
					curl_multi_remove_handle(s.multi, j.easy);
					curl_easy_cleanup(j.easy);
				}
				s.jobs.erase(s.jobs.begin() + (long)i);
			}
			break;
		}
	}
}

// Olvida lo averiguado (se llama al recargar la lista).
inline void clearCache()
{
	auto& s = detail::st();
	s.probeCache.clear();
	s.sizeCache.clear();
}

// Empieza a averiguar si el servidor de `url` admite rangos (se recuerda por URL).
inline std::shared_ptr<Shared> start(const std::string& url)
{
	auto& cache = detail::st().probeCache;
	auto it = cache.find(url);
	if (it != cache.end())
	{
		const bool fresh = it->second.first == Yes ||
		                   (std::chrono::steady_clock::now() - it->second.second) < std::chrono::seconds(60);
		if (fresh)
		{
			auto sh = std::make_shared<Shared>();
			sh->state = it->second.first;
			return sh;
		}
		cache.erase(it); // un "No" viejo: se vuelve a consultar
	}
	return detail::launch(url, false, url);
}

// Averigua cuanto pesa el archivo remoto (tamano aproximado del zip de actualizacion) y, si el
// servidor admite rangos, cuanto ocupara extraido. state = Yes si se supo el tamano.
inline std::shared_ptr<Shared> startSize(const std::string& url)
{
	auto it = detail::st().sizeCache.find(url);
	if (it != detail::st().sizeCache.end())
	{
		auto sh = std::make_shared<Shared>();
		sh->size = it->second.size;
		sh->usize = it->second.usize;
		sh->range = it->second.range;
		sh->state = it->second.size > 0 ? Yes : No;
		return sh;
	}
	return detail::launch(url, true, std::string());
}

#else // sin modo directo en esta plataforma

inline void tick() {}

inline void clearCache() {}

inline std::shared_ptr<Shared> start(const std::string&)
{
	auto sh = std::make_shared<Shared>();
	sh->state = No;
	return sh;
}

inline std::shared_ptr<Shared> startSize(const std::string&)
{
	auto sh = std::make_shared<Shared>();
	sh->state = No;
	return sh;
}

#endif

} // namespace rangeprobe
