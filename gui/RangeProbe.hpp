#pragma once

// ---------------------------------------------------------------------------
// Averigua (en segundo plano) si el servidor de un zip admite descarga por rangos,
// o sea, si ese componente se podra instalar en modo directo (sin guardar el zip).
// Sirve para que el detalle del componente muestre el espacio correcto ANTES de
// instalar. La decision real se vuelve a tomar al instalar (Package::installDirect).
//
// El resultado se guarda por servidor (esquema + host), asi que solo la primera vez
// que se abre un componente de un servidor se hace la consulta.
// Todo en este header (sin .cpp) para no tocar el Makefile.
// ---------------------------------------------------------------------------

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#if defined(SWITCH) && !defined(NETWORK_MOCK)
#define HBS_RANGE_PROBE 1
#include "../libs/get/src/nspinstall/HttpByteSource.hpp"
#include "../libs/get/src/ZipDirecto.hpp"
#else
#define HBS_RANGE_PROBE 0
#endif

namespace rangeprobe {

enum State { Unknown = 0, Yes = 1, No = 2 };

struct Shared
{
	std::atomic<int> state{Unknown};
	std::atomic<unsigned long long> size{0}; // solo startSize(): bytes del archivo remoto (0 = no se supo)
	std::atomic<unsigned long long> usize{0}; // solo startSize(): bytes que ocupan los archivos ya extraidos (0 = no se supo)
	std::atomic<bool> range{false};           // solo startSize(): el servidor admite rangos (se puede instalar directo)
};

inline std::mutex& cacheMutex()
{
	static std::mutex m;
	return m;
}

inline std::map<std::string, int>& cache()
{
	static std::map<std::string, int> c;
	return c;
}

// "https://host" de una URL (clave del cache)
inline std::string hostKey(const std::string& url)
{
	size_t s = url.find("://");
	size_t e = url.find('/', s == std::string::npos ? 0 : s + 3);
	return url.substr(0, e);
}

// Empieza la consulta. Si ya se sabe el resultado de ese servidor, el estado sale listo.
// Si no se puede usar el modo directo en esta plataforma, sale "No" de inmediato.
inline std::shared_ptr<Shared> start(const std::string& url)
{
	auto sh = std::make_shared<Shared>();
#if HBS_RANGE_PROBE
	if (url.empty())
	{
		sh->state = No;
		return sh;
	}
	const std::string key = hostKey(url);
	{
		std::lock_guard<std::mutex> lk(cacheMutex());
		auto it = cache().find(key);
		if (it != cache().end())
		{
			sh->state = it->second;
			return sh;
		}
	}
	std::thread([sh, url, key]() {
		std::string err;
		nspinstall::HttpByteSource src(url, 1);
		const int res = src.OpenByRangeProbe(err) ? Yes : No;
		{
			std::lock_guard<std::mutex> lk(cacheMutex());
			cache()[key] = res;
		}
		sh->state = res;
	}).detach();
#else
	(void)url;
	sh->state = No;
#endif
	return sh;
}

// Averigua en segundo plano cuanto pesa el archivo remoto (para mostrar el tamano
// aproximado del zip de actualizacion). Primero pide 1 byte por rango; si el servidor
// no lo admite, intenta una consulta normal de cabeceras. state = Yes si se supo el
// tamano (en `size`), No si no se pudo.
inline std::shared_ptr<Shared> startSize(const std::string& url)
{
	auto sh = std::make_shared<Shared>();
#if HBS_RANGE_PROBE
	if (url.empty())
	{
		sh->state = No;
		return sh;
	}
	struct Info { unsigned long long size, usize; bool range; };
	static std::map<std::string, Info> sizeCache;
	{
		std::lock_guard<std::mutex> lk(cacheMutex());
		auto it = sizeCache.find(url);
		if (it != sizeCache.end())
		{
			sh->size = it->second.size;
			sh->usize = it->second.usize;
			sh->range = it->second.range;
			sh->state = it->second.size > 0 ? Yes : No;
			return sh;
		}
	}
	std::thread([sh, url]() {
		std::string err;
		nspinstall::HttpByteSource src(url, 1);
		bool ok = src.OpenByRangeProbe(err);
		if (ok)
		{
			// con rangos tambien se lee el indice del zip: da lo que ocupara ya extraido
			zipdirect::Index idx;
			if (zipdirect::readIndex(src, src.Size(), idx))
			{
				unsigned long long total = 0;
				for (const auto& e : idx.entries)
					if (!e.isDir())
						total += e.usize;
				sh->usize = total;
				sh->range = true;
			}
		}
		if (!ok)
		{
			nspinstall::HttpByteSource src2(url, 1);
			ok = src2.Open(err);
			if (ok)
				sh->size = (unsigned long long)src2.Size();
		}
		else
			sh->size = (unsigned long long)src.Size();
		const unsigned long long sz = sh->size.load();
		if (sz > 0)
		{
			std::lock_guard<std::mutex> lk(cacheMutex());
			sizeCache[url] = Info{sz, sh->usize.load(), sh->range.load()};
		}
		sh->state = sz > 0 ? Yes : No;
	}).detach();
#else
	(void)url;
	sh->state = No;
#endif
	return sh;
}

} // namespace rangeprobe
