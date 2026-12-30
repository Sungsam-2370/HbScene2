#include "./repos/Repo.hpp"
#include "Utils.hpp"
#include "ZipUtil.hpp"
#include "Cancel.hpp"
#include "TransferStats.hpp"
// Instalacion directa (instalar el zip mientras se baja, sin guardarlo): solo en Switch real.
// En las demas plataformas (y en el mock de red) no se compila nada de esto.
#if defined(SWITCH) && !defined(NETWORK_MOCK)
#define HBS_DIRECT_INSTALL 1
#include "ZipDirecto.hpp"
#include "nspinstall/HttpByteSource.hpp"
#include <sys/statvfs.h>
#else
#define HBS_DIRECT_INSTALL 0
#endif
#include "./repos/constants.h"
#include "rapidjson/document.h"
#include "rapidjson/istreamwrapper.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>
#define u8 uint8_t

#if defined(__WIIU__)
// include xml files for legacy hb app store support
#include "tinyxml.h"
#endif

// ---------------------------------------------------------------------------
// Manifest "automatico": cuando el zip 1 no trae manifest.install el programa genera uno
// (todo "U:") y lo marca con esta primera linea. Solo en ese caso los zips adicionales
// (zip_url_2...) agregan sus archivos al mismo manifest, para que se borren al desinstalar.
// Un manifest.install escrito por el autor del zip NUNCA se modifica.
// El marcador empieza con '#': el lector de manifest lo ignora como cualquier linea que no es una operacion.
// ---------------------------------------------------------------------------
static const char* const kAutoManifestMarker = "# manifest-automatico";

// true solo si el archivo existe y su primera linea es el marcador; devuelve todas sus lineas
static bool readAutoManifest(const std::string& path, std::vector<std::string>& lines)
{
	std::ifstream f(path);
	if (!f.good())
		return false;
	std::string line;
	bool first = true;
	while (std::getline(f, line))
	{
		while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
			line.pop_back();
		if (first && line != kAutoManifestMarker)
			return false;
		first = false;
		lines.push_back(line);
	}
	return !first;
}

static bool isAutoManifest(const std::string& path)
{
	std::vector<std::string> lines;
	return readAutoManifest(path, lines);
}

// arma el contenido nuevo del manifest automatico con "U: <nombre>" por cada archivo que
// aun no este. Devuelve false si no hay nada que escribir (manifest ajeno, inexistente o sin cambios)
static bool autoManifestAppend(const std::string& path, const std::vector<std::string>& names, std::string& out)
{
	std::vector<std::string> lines;
	if (!readAutoManifest(path, lines))
		return false;
	std::unordered_set<std::string> have(lines.begin(), lines.end());
	bool added = false;
	for (const auto& n : names)
	{
		if (n.empty())
			continue;
		std::string l = "U: " + n;
		if (have.insert(l).second)
		{
			lines.push_back(l);
			added = true;
		}
	}
	if (!added)
		return false;
	out.clear();
	for (const auto& l : lines)
		out += l + "\n";
	return true;
}

// carpetas del zip que quedan vacias (ninguna otra entrada cuelga de ellas), con la '/' final.
// Se listan en el manifest como "U: ruta/carpeta/" para que se creen al instalar.
static std::vector<std::string> emptyDirsOf(const std::vector<std::string>& files, const std::vector<std::string>& dirs)
{
	std::unordered_set<std::string> parents; // toda carpeta que contiene algo
	auto addParents = [&](const std::string& p) {
		size_t pos = 0;
		while ((pos = p.find('/', pos)) != std::string::npos)
		{
			parents.insert(p.substr(0, pos + 1));
			pos++;
		}
	};
	for (const auto& f : files)
		addParents(f);
	for (const auto& d : dirs)
		if (d.size() > 1)
			addParents(d.substr(0, d.size() - 1)); // sin la '/' final: la carpeta no es su propio padre

	std::vector<std::string> result;
	std::unordered_set<std::string> seen;
	for (const auto& d : dirs)
		if (d.size() > 1 && d.back() == '/' && parents.find(d) == parents.end() && seen.insert(d).second)
			result.push_back(d);
	return result;
}

Package::Package(int state)
{
	this->pkg_name = "?";
	this->title = "???";
	this->author = "Unknown";
	this->version = "0.0.0";
	this->short_desc = "N/A";
	this->long_desc = "N/A";

	this->license = "";
	this->pagina = "";
	this->changelog = "";
	this->url = "";
	this->updated = "";
	this->updated_timestamp = 0;

	this->download_size = 0;
	this->extracted_size = 0;
	this->downloads = 0;

	this->category = "_all";
	this->binary = "none";

	this->status = state;
	this->screens = 0;
}

Package::~Package() = default;

std::string Package::toString() const
{
	return "[" + this->pkg_name + "] (" + this->version + ") \"" + this->title + "\" - " + this->short_desc;
}

bool Package::downloadZip(std::string_view tmp_path, float*, bool resume, int zipIndex, int zipTotal) const
{
	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_DOWNLOADING, zipIndex, zipTotal);

	// fetch zip file to tmp directory using curl
	printf("--> Downloading %s to %s%s\n", this->pkg_name.c_str(), tmp_path.data(), resume ? " (resuming)" : "");
	auto zipUrl = this->mRepo->getZipUrl(*this);

	if (zipUrl.empty()) {
		printf("--> ERROR: No download url found for %s\n", this->pkg_name.c_str());
		return false;
	}

	std::string downloadPath = std::string(tmp_path) + this->pkg_name + getUrlFileExt();
	
	// passing metadata allows us to note some headers for resume support
	download_metadata_t metadata = {};
	metadata.content_length = this->download_size;
	
	bool success = downloadFileToDiskWithMetadata(zipUrl, downloadPath, resume, &metadata);

	// cancelado por el usuario: se borra lo descargado a medias (no se reanuda)
	if (!success && libget_cancelled())
	{
		std::remove(downloadPath.c_str());
		std::remove(getMetadataPath(downloadPath).c_str());
		return false;
	}
	
	// if the download filed, but some data was received, record any metadata
	// (saves whether or not resume was requested)
	if (!success)
	{
		struct stat file_info = {};
		if (stat(downloadPath.c_str(), &file_info) == 0 && file_info.st_size > 0)
		{
			if (!metadata.etag.empty() || metadata.content_length > 0)
			{
				printf("--> Saving download metadata for resume validation\n");
				saveDownloadMetadata(downloadPath, metadata);
			}
		}
		
		if (resume)
		{
			printf("--> Resume failed. File may have changed on server. Try downloading without --resume\n");
		}
	}
	else
	{
		// Download succeeded, clean up any metadata file
		std::string metapath = getMetadataPath(downloadPath);
		std::remove(metapath.c_str());
	}
	
	return success;
}

bool Package::downloadExtraZip(std::string_view tmp_path, float*, bool resume, int zipIndex, int zipTotal) const
{
	const std::string& url = getExtraZipUrl(zipIndex);
	if (url.empty())
		return false; // no existe ese zip, nada que hacer

	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_DOWNLOADING, zipIndex, zipTotal);

	printf("--> Downloading zip %d/%d for %s to %s%s\n", zipIndex, zipTotal, this->pkg_name.c_str(), tmp_path.data(), resume ? " (resuming)" : "");

	// nombre temporal distinto por zip para no pisar los demas: <pkg>_N.zip
	std::string downloadPath = std::string(tmp_path) + this->pkg_name + "_" + std::to_string(zipIndex) + ".zip";
	download_metadata_t metadata = {};

	bool success = downloadFileToDiskWithMetadata(url, downloadPath, resume, &metadata);

	// cancelado por el usuario: se borra lo descargado a medias (no se reanuda)
	if (!success && libget_cancelled())
	{
		std::remove(downloadPath.c_str());
		std::remove(getMetadataPath(downloadPath).c_str());
		return false;
	}

	if (!success)
	{
		struct stat file_info = {};
		if (stat(downloadPath.c_str(), &file_info) == 0 && file_info.st_size > 0)
		{
			if (!metadata.etag.empty() || metadata.content_length > 0)
			{
				printf("--> Saving download metadata for resume validation\n");
				saveDownloadMetadata(downloadPath, metadata);
			}
		}
		if (resume)
			printf("--> Resume failed. File may have changed on server. Try downloading without --resume\n");
	}
	else
	{
		std::string metapath = getMetadataPath(downloadPath);
		std::remove(metapath.c_str());
	}

	return success;
}

std::string Package::getUrlFileExt() const
{
	std::string urlEnding = ".zip"; // assume zip

	auto zipUrl = this->mRepo->getZipUrl(*this);

	if (!zipUrl.ends_with(".zip")) { // only do something if it's not a .zip already
		auto lastDotPos = zipUrl.find_last_of(".");
		if (lastDotPos != std::string::npos) {
			// slash found, grab the file ending
			std::string ending = zipUrl.substr(lastDotPos);
			urlEnding = ending;
			// printf("--> Found file ending: %s\n", urlEnding.c_str());
		}
	}

	return urlEnding;
}

// This method returns 0 through 100 representing how much of the file is downloaded, or 
// returns negative for a partial download not being possible. It can be called before passing resume=true
// to downloadZip()
int Package::hasPartialDownload(std::string_view tmp_path) const
{
	std::string downloadPath = std::string(tmp_path) + this->pkg_name + getUrlFileExt();
	struct stat file_info = {};
	
	// File must exist and not be empty
	if (stat(downloadPath.c_str(), &file_info) == 0 && file_info.st_size > 0)
	{
		// do we have any existing metadata?
		download_metadata_t saved_metadata = {};
		bool has_saved_metadata = loadDownloadMetadata(downloadPath, &saved_metadata);
		
		// validate whatever we can against the current headers (in case the file changed, eg on a new update)
		if (has_saved_metadata && !saved_metadata.etag.empty())
		{
			auto zipUrl = this->mRepo->getZipUrl(*this);
			if (!zipUrl.empty())
			{
				download_metadata_t remote_metadata = {};
				if (getRemoteFileMetadata(zipUrl, &remote_metadata))
				{
					// etag check
					if (!remote_metadata.etag.empty() && remote_metadata.etag != saved_metadata.etag)
					{
						printf("--> Warning: Remote file ETag changed (was %s, now %s)\n", 
							   saved_metadata.etag.c_str(), remote_metadata.etag.c_str());
						return -1;
					}
					
					// content length check
					if (remote_metadata.content_length > 0 && saved_metadata.content_length > 0 &&
						remote_metadata.content_length != saved_metadata.content_length)
					{
						printf("--> Warning: Remote file size changed (was %ld, now %ld)\n",
							   saved_metadata.content_length, remote_metadata.content_length);
						return -1;
					}
				}
			}
		}
		
		// How far along was the download given our partial?
		if (this->download_size > 0)
		{
			int percentage = (int)((file_info.st_size * 100) / this->download_size);
			return (percentage >= 100) ? 99 : percentage; // 100 would be misleading
		}
		else
		{
			// total size may not always be available, fallback just return 1%
			return 1;
		}
	}
	
	return -1; // cannot resume!
}

long Package::getPartialDownloadSize(std::string_view tmp_path) const
{
	std::string downloadPath = std::string(tmp_path) + this->pkg_name + getUrlFileExt();
	struct stat file_info = {};
	
	if (stat(downloadPath.c_str(), &file_info) == 0)
	{
		return file_info.st_size;
	}
	
	return 0;
}

bool Package::install(const std::string& pkg_path, const std::string& tmp_path, int zipIndex, int zipTotal)
{
	printf("Going to install %s\n", this->pkg_name.c_str());
	// assumes that download was called first
	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_ANALYZING, zipIndex, zipTotal);

	if (networking_callback != nullptr)
		networking_callback(nullptr, 1.0);

	std::string downloadedFilePath = tmp_path + this->pkg_name + getUrlFileExt();

	// Automatically delete the downloaded zip when this function exits,
	// whether it succeeds or fails (RAII guard).
	struct ZipGuard {
		const std::string& path;
		~ZipGuard() { std::remove(path.c_str()); }
	} zipGuard{ downloadedFilePath };

#ifdef NETWORK_MOCK
	// for network mocking, copy over a /mock.zip to the expected download path
	cp(ROOT_PATH "mock.zip", (downloadedFilePath).c_str());
#endif

	// check file size to see if it's 0 bytes
	struct stat sbuff = {};
	stat((downloadedFilePath).c_str(), &sbuff);
	if (sbuff.st_size == 0)
	{
		printf("--> ERROR: Downloaded file is empty\n");
		return false;
	}

	printf("--> Downloaded file size: %lld\n", (long long)sbuff.st_size);

	// our internal path of where the manifest will be
	std::string ManifestPathInternal = "manifest.install";
	std::string ManifestPath = pkg_path + this->pkg_name + "/" + ManifestPathInternal;

	// before we uninstall, open up the current manifest, and get all the files in it
	// (later we will remove any that aren't in the new manifest)
	Manifest existingManifest(ManifestPath, ROOT_PATH);

	std::unordered_set<std::string> existing_package_paths;
	if (existingManifest.isValid() && manifest.isValid())
	{
		// go through its paths, add them our existing set
		for (const auto& entry : manifest.getEntries())
		{
			ManifestOp op = entry.operation;
			if (op == MUPDATE || op == MEXTRACT)
			{
				existing_package_paths.insert(entry.path);
			}
		}
	}

	printf("--> Existing manifest valid: %d\n", existingManifest.isValid());
	//! Open the Zip file
	UnZip HomebrewZip(downloadedFilePath);
	printf("--> Opened Zip file\n");

	// location of the info.json within the zip
	std::string jsonPathInternal = "info.json";
	std::string jsonPath = pkg_path + this->pkg_name + "/" + jsonPathInternal;
	
	printf("--> Extracting to %s\n", pkg_path.c_str());
	//! Check if it's a valid Zip file
	if (HomebrewZip.IsValid())
	{
		printf("--> Valid Zip file\n");
		//! First extract the Manifest
		if (HomebrewZip.ExtractFile(ManifestPathInternal, ManifestPath) != 0 && isAutoManifest(ManifestPath))
		{
			// este zip no trae manifest: el automatico de una instalacion anterior (que incluye los
			// archivos de aquel zip y de los zips adicionales) ya no vale, se vuelve a generar
			std::remove(ManifestPath.c_str());
		}

		//! Then extract the info.json file (to know what version we have installed and stuff)
		HomebrewZip.ExtractFile(jsonPathInternal, jsonPath);
	} else {
		printf("--> NOTICE: Downloaded file is not a valid zip, just copying to SD root\n");
		// TODO: support other file types, copying to their destinations
	}

	this->manifest = Manifest(ManifestPath, ROOT_PATH);

	printf("--> Manifest valid: %d\n", manifest.isValid());
	if (!manifest.isValid() && manifest.isFakeManifestPossible())
	{
		printf("--> ERROR: Manifest invalid/doesn't exist but recoverable\n");
#ifndef NETWORK_MOCK
		printf("--> Manifest invalid/doesn't exist but recoverable, generating pseudo-manifest\n");
		if (HomebrewZip.IsValid())
		{
			printf("HB zip is valid\n");
			// generate a pseudo-manifest from the zip file
			std::vector<std::string> zipNames = HomebrewZip.PathDump();
			// carpetas vacias del zip: se listan ("U: ruta/carpeta/") para que se creen al instalar
			for (const auto& d : emptyDirsOf(zipNames, HomebrewZip.DirDump()))
				zipNames.push_back(d);
			this->manifest = Manifest(zipNames, ROOT_PATH);
		} else {
			printf("Not a zip but going for it\n");
			// we're not a zip, so just put our one file path in the manifest

			// since we don't know where to put the files, put them in a default app location
			// #if defined(__WIIU__)
			// 	platformDefault = "wiiu/apps/";
			// #elif defined(WII)
			// 	platformDefault = "apps/";
			// #elif defined(SWITCH)
			// 	platformDefault = "switch/";
			// #elif defined(_3DS)
			// 	platformDefault = "3ds/";
			// #endif

			std::string platformDefault = "";
			std::string ext = getUrlFileExt();
			if (ext == ".3dsx") {
				platformDefault = "3ds/";
			} else if (ext == ".cia") {
				// TODO: where should these go? they need a post install step
			} else if (ext == ".nro") {
				platformDefault = "switch/";
			} else if (ext == ".rpx" || ext == ".wuhb") {
				platformDefault = "wiiu/apps/";
			} else {
				// assume wii format
				platformDefault = "apps/";
			}

			printf("Continuing with %s\n", platformDefault.c_str());
			std::string destFilePath = platformDefault + this->pkg_name + ext;
			std::vector<std::string> entries = { destFilePath };
			this->manifest = Manifest(entries, ROOT_PATH);
		}

		// write the pseudo-manifest to the internal package .get directory
		mkpath((pkg_path + this->pkg_name).c_str());

		std::ofstream pseudomanifest(ManifestPath);
		printf("--> Writing pseudo-manifest to %s\n", ManifestPath.c_str());
		pseudomanifest << kAutoManifestMarker << std::endl;
		for (const auto& entry : manifest.getEntries()) {
			pseudomanifest << entry.raw << std::endl;
		}
		pseudomanifest.close();

		// write a pseudo-info.json here too
		// TODO: load other attributes from the package, besides version
		printf("--> Writing pseudo-info.json to %s\n", jsonPath.c_str());
		std::ofstream pseudojson(jsonPath);
		pseudojson << "{\"version\":\"" << this->version << "\"}" << std::endl;
		pseudojson.close();
#endif
	}

	std::unordered_set<std::string> incoming_package_paths;

	if (manifest.isValid() && HomebrewZip.IsValid())
	{
		// get all file info from within the zip, for every path
		auto infoMap = HomebrewZip.GetPathToFilePosMapping();

		if (libget_status_callback != nullptr)
			libget_status_callback(STATUS_INSTALLING, zipIndex, zipTotal);

		int i = 0;
		const auto& entries = manifest.getEntries();
		for (const auto& entry : entries)
		{
			if (libget_cancelled())
			{
				printf("--> Instalacion cancelada por el usuario\n");
				return false;
			}

			if (networking_callback != nullptr) {
				double progress = (double)(i + 1) / (double)entries.size();
				networking_callback(nullptr, progress);
			}

			i++;

			std::string Path = entry.zip_path;
			std::string ExtractPath = entry.path;
			auto pathCStr = Path.c_str();
			auto ePathCStr = ExtractPath.c_str();

			// track this specific file for later, when we remove files that we don't have entries for
			incoming_package_paths.insert(ExtractPath);

			// carpeta (vacia) listada en el manifest, p. ej. "U: switch/juego/cache/C/": solo se crea.
			// Antes se ignoraba y el juego se encontraba sin las carpetas que esperaba.
			if (!ExtractPath.empty() && ExtractPath.back() == '/' && entry.operation != MLOCAL && entry.operation != NOP)
			{
				std::string d = ExtractPath;
				while (!d.empty() && d.back() == '/')
					d.pop_back();
				if (!d.empty())
				{
					g_libget_created.beforeDir(d);
					CreateSubfolder(d);
				}
				continue;
			}

			// lookup this path from our map, to get its file info
			auto mapResult = infoMap.find(Path);
			if (mapResult == infoMap.end())
			{
				// auto onlyZipPaths = HomebrewZip.PathDump();
				// for (auto zipPath : onlyZipPaths)
				// {
				// 	printf("zip path: %s\n", zipPath.c_str());
				// }
				printf("--> ERROR: Could not find [%s] path in zip file\n", pathCStr);
				continue;
			}

			auto filePos = mapResult->second;

			int resp = 0;
			switch (entry.operation)
			{
			case MEXTRACT:
				//! Simply Extract, with no checks or anything, won't be deleted upon removal
				info("%s : EXTRACT\n", pathCStr);
				resp = HomebrewZip.Extract(ePathCStr, filePos);
				break;
			case MUPDATE:
				info("%s : UPDATE\n", pathCStr);
				resp = HomebrewZip.Extract(ePathCStr, filePos);
				break;
			case MGET:
			{
				info("%s : GET\n", pathCStr);
				struct stat sbuff = {};
				if (stat(ePathCStr, &sbuff) != 0) //! File doesn't exist, extract
					resp = HomebrewZip.Extract(ePathCStr, filePos);
				else
					info("File already exists, skipping...");
				break;
			}
			default:
				info("%s : NOP\n", ePathCStr);
				break;
			}

			if (resp < 0)
			{
				printf("--> Some issue happened while extracting! Error: %d\n", resp);
				return false;
			}
		}

		// done installing new files, go through the remaining files that we didn't just visit
		// and remove them (files that WERE in our old manifest, and AREN'T in the new one we got)
		for (auto& path : existing_package_paths)
		{
			// only continue if it's not in our incoming package path set
			if (incoming_package_paths.find(path) == incoming_package_paths.end())
			{
				if (!path.empty() && path.back() == '/')
				{
					// carpeta listada que ya no esta en el manifest nuevo: solo se borra si sigue vacia
					std::string d = path;
					while (!d.empty() && d.back() == '/')
						d.pop_back();
					if (!d.empty())
						rmdir(d.c_str());
					continue;
				}
				std::remove(path.c_str());
				// printf("REMOVING: %s\n", path.c_str());
			}
		}
	}
	else
	{
		//! Extract the whole zip
		//		printf("No manifest found: extracting the Zip\n");
		//		HomebrewZip.ExtractAll("sdroot/");
		// TODO: generate a manifest here, it's needed for deletion

		if (!HomebrewZip.IsValid())
		{
			// our zip was no good, so just copy over the file to the destination
			// it's the first file in the pseudo-manifest
			
			// make a folder for the base name of the target file
			auto containingDir = dir_name(manifest.getEntries().front().path);
			mkpath(containingDir.c_str());

			auto firstEntry = manifest.getEntries().front();
			rename(downloadedFilePath.c_str(), firstEntry.path.c_str());
			printf("--> Moved %s to %s\n", downloadedFilePath.c_str(), firstEntry.path.c_str());
		}
		else if (!manifest.isFakeManifestPossible())
		{
			printf("--> Invalid/No manifest file found (or error writing manifest download)! Refusing to extract.\n");
			return false;
		}
	}

	return true;
}

#if HBS_DIRECT_INSTALL
// escribe un archivo pequeno (manifest, info.json) anotandolo para poder deshacer
static bool directWriteSmall(const std::string& path, const std::string& data)
{
	mkpath(dir_name(path));
	int fd = libgetOpenForWrite(path);
	if (fd < 0)
		return false;
	size_t off = 0;
	bool ok = true;
	while (off < data.size())
	{
		ssize_t n = ::write(fd, data.data() + off, data.size() - off);
		if (n <= 0)
		{
			ok = false;
			break;
		}
		off += (size_t)n;
	}
	if (::close(fd) != 0)
		ok = false;
	return ok;
}

// ninguna ruta de destino puede salirse de la SD
static bool directBadPath(const std::string& p)
{
	if (p.empty())
		return true;
	size_t i = 0;
	while (i <= p.size())
	{
		size_t j = p.find('/', i);
		if (j == std::string::npos)
			j = p.size();
		if (j - i == 2 && p.compare(i, 2, "..") == 0)
			return true;
		i = j + 1;
	}
	return false;
}
#endif

std::string Package::getBaseZipUrl() const
{
	return this->mRepo ? this->mRepo->getZipUrl(*this) : std::string();
}

// ---------------------------------------------------------------------------
// Instalacion directa de un zip (ver ZipDirecto.hpp)
// ---------------------------------------------------------------------------
int Package::installDirect(const std::string& pkg_path, int zipIndex, int zipTotal)
{
#if !HBS_DIRECT_INSTALL
	(void)pkg_path;
	(void)zipIndex;
	(void)zipTotal;
	return DIRECT_CLASSIC;
#else
	// el camino normal necesita el manifest ANTERIOR (para borrar los archivos que ya no esten):
	// si se abandona el modo directo despues de leer el nuevo, se devuelve como estaba
	const Manifest savedManifest = this->manifest;

	// no se pudo / no aplica: se hace lo de siempre (bajar el zip y extraerlo)
	auto classic = [&](const std::string& why) {
		this->manifest = savedManifest;
		printf("--> Instalacion directa no usada (zip %d): %s\n", zipIndex, why.c_str());
		if (g_xfer.dirNote.empty())
			g_xfer.dirNote = why;
		return (int)DIRECT_CLASSIC;
	};
	// error que no se arregla reintentando por otro camino
	auto stop = [&](const std::string& msg) {
		printf("--> Instalacion directa detenida (zip %d): %s\n", zipIndex, msg.c_str());
		if (!msg.empty())
			this->runtime_install_status = msg;
		return (int)DIRECT_STOP;
	};

	const bool isBase = (zipIndex == 1);

	if (!libgetDirectInstallEnabled())
		return classic("desactivada (directo=0 en extraccion.cfg)");
	if (libget_download_connections <= 1)
		return classic("esta plataforma no usa conexiones en paralelo");
	if (libget_cancelled())
		return DIRECT_STOP;

	const std::string url = isBase ? this->mRepo->getZipUrl(*this) : getExtraZipUrl(zipIndex);
	if (url.empty())
		return classic("sin direccion de descarga");
	if (isBase && getUrlFileExt() != ".zip")
		return classic("el archivo no es un .zip");

	// mientras se consulta al servidor (1-2 segundos) se muestra "Analizando"
	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_ANALYZING, zipIndex, zipTotal);
	if (networking_callback != nullptr)
		networking_callback(nullptr, 1.0);

	int conns = libgetDirectConnections();
	if (conns <= 0)
		conns = 8;
	nspinstall::HttpByteSource src(url, conns);
	std::string err;
	// se exige una respuesta 206 real a un pedido por rango (no basta con la cabecera Accept-Ranges)
	if (!src.OpenByRangeProbe(err))
		return classic(err);

	zipdirect::Index idx;
	if (!zipdirect::readIndex(src, src.Size(), idx))
		return classic("no se pudo leer el indice del zip: " + idx.why);
	if (libget_cancelled())
		return DIRECT_STOP;

	auto writeSmall = directWriteSmall;
	auto badPath = directBadPath;

	zipdirect::Plan plan;
	std::unordered_set<std::string> existing_package_paths;
	std::unordered_set<std::string> incoming_package_paths;
	std::vector<std::string> emptyDirs; // carpetas vacias listadas en el manifest (se crean aparte)
	size_t missingInZip = 0; // archivos del manifest que NO estan en el zip (se omitian sin avisar)
	std::string missingSample;

	if (isBase)
	{
		const std::string ManifestPath = pkg_path + this->pkg_name + "/manifest.install";
		const std::string jsonPath = pkg_path + this->pkg_name + "/info.json";

		// igual que el camino normal: antes de reemplazar el manifest, se anotan los archivos
		// del anterior para borrar despues los que ya no esten
		Manifest existingManifest(ManifestPath, ROOT_PATH);
		if (existingManifest.isValid() && manifest.isValid())
		{
			for (const auto& entry : manifest.getEntries())
				if (entry.operation == MUPDATE || entry.operation == MEXTRACT)
					existing_package_paths.insert(entry.path);
		}

		std::string mBytes, jBytes, why;
		bool haveManifest = false;
		long mi = idx.find("manifest.install");
		if (mi >= 0)
		{
			if (!zipdirect::readEntryBytes(src, idx, idx.entries[mi], mBytes, 8u << 20, why))
				return classic("no se pudo leer manifest.install: " + why);
			haveManifest = true;
		}
		long ji = idx.find("info.json");
		bool haveJson = false;
		if (ji >= 0)
		{
			if (!zipdirect::readEntryBytes(src, idx, idx.entries[ji], jBytes, 8u << 20, why))
				return classic("no se pudo leer info.json: " + why);
			haveJson = true;
		}

		if (haveManifest && !writeSmall(ManifestPath, mBytes))
			return stop("No se pudo escribir en la SD (manifest.install).\nRevisa que la SD no este llena ni protegida.");
		if (!haveManifest && isAutoManifest(ManifestPath))
			std::remove(ManifestPath.c_str()); // el automatico de una instalacion anterior ya no vale (ver install())
		if (haveJson && !writeSmall(jsonPath, jBytes))
			return stop("No se pudo escribir en la SD (info.json).\nRevisa que la SD no este llena ni protegida.");

		this->manifest = Manifest(ManifestPath, ROOT_PATH);
		if (!manifest.isValid() && manifest.isFakeManifestPossible())
		{
			// sin manifest utilizable: se instalan todos los archivos del zip (como el camino normal)
			std::vector<std::string> names;
			std::vector<std::string> dirNames;
			for (const auto& e : idx.entries)
			{
				if (!e.isDir())
					names.push_back(e.name);
				else if (!badPath(e.name))
					dirNames.push_back(e.name);
			}
			// carpetas vacias del zip: se listan ("U: ruta/carpeta/") para que se creen al instalar
			for (const auto& d : emptyDirsOf(names, dirNames))
				names.push_back(d);
			this->manifest = Manifest(names, ROOT_PATH);

			std::string pm = std::string(kAutoManifestMarker) + "\n";
			for (const auto& entry : manifest.getEntries())
				pm += entry.raw + "\n";
			if (!writeSmall(ManifestPath, pm))
				return stop("No se pudo escribir en la SD (manifest.install).");
			if (!writeSmall(jsonPath, "{\"version\":\"" + this->version + "\"}\n"))
				return stop("No se pudo escribir en la SD (info.json).");
		}
		if (!manifest.isValid())
			return classic("manifest invalido");

		for (const auto& entry : manifest.getEntries())
		{
			incoming_package_paths.insert(entry.path);

			// carpeta vacia listada en el manifest ("U: ruta/carpeta/"): antes se saltaba sin crearla
			if (!entry.path.empty() && entry.path.back() == '/' &&
			    (entry.operation == MEXTRACT || entry.operation == MUPDATE || entry.operation == MGET))
			{
				emptyDirs.push_back(entry.path);
				continue;
			}

			const long ei = idx.find(entry.zip_path);
			if (ei < 0)
			{
				printf("--> ERROR: Could not find [%s] path in zip file\n", entry.zip_path.c_str());
				if (++missingInZip <= 5)
					missingSample += (missingSample.empty() ? "" : "\n") + entry.zip_path;
				continue;
			}
			const zipdirect::Entry& en = idx.entries[(size_t)ei];

			bool want = false;
			switch (entry.operation)
			{
			case MEXTRACT:
			case MUPDATE:
				want = true;
				break;
			case MGET:
			{
				struct stat sb = {};
				want = (stat(entry.path.c_str(), &sb) != 0); // solo si no existe
				break;
			}
			default:
				break;
			}
			if (!want || en.isDir())
				continue;
			if (!en.unsupported.empty())
				return classic("archivo no compatible en el zip: " + en.unsupported);
			if (badPath(entry.path))
				return classic("ruta de destino no valida");
			plan.add((size_t)ei, entry.path);
		}
	}
	else
	{
		// zips adicionales: se extrae todo directo a la SD, sin manifest
		for (size_t i = 0; i < idx.entries.size(); i++)
		{
			const zipdirect::Entry& en = idx.entries[i];
			if (en.isDir())
				continue;
			if (!en.unsupported.empty())
				return classic("archivo no compatible en el zip: " + en.unsupported);
			const std::string dest = std::string(ROOT_PATH) + en.name;
			if (badPath(en.name))
				return classic("ruta de destino no valida");
			plan.add(i, dest);
		}
	}

	// espacio en la SD: lo que se va a escribir (el zip ya no ocupa lugar)
	{
		struct statvfs vfs = {};
		if (statvfs(ROOT_PATH, &vfs) == 0)
		{
			const std::uint64_t avail = (std::uint64_t)vfs.f_bavail * (std::uint64_t)vfs.f_frsize;
			std::uint64_t need = plan.uncompressedBytes(idx) + (8ull << 20);
			if (avail < need)
			{
				// lo que se va a sobreescribir libera su espacio
				std::uint64_t reclaim = 0;
				for (const auto& kv : plan.targets)
					for (const auto& dst : kv.second)
					{
						struct stat sb = {};
						if (stat(dst.c_str(), &sb) == 0)
							reclaim += (std::uint64_t)sb.st_size;
					}
				need = need > reclaim ? need - reclaim : 0;
			}
			if (avail < need)
				return stop("No hay espacio suficiente en la SD: se necesitan unos " +
				            getHumanReadableBytes(need) + " y hay " + getHumanReadableBytes(avail) + " libres.");
		}
	}

	// A PARTIR DE AQUI se muestra "Instalacion directa" y se baja + extrae + escribe a la vez
	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_DIRECT, zipIndex, zipTotal);
	if (networking_callback != nullptr)
		networking_callback(nullptr, 0.0);

	printf("--> Instalacion directa de [%s] zip %d/%d: %zu archivos, %s en la SD, %d conexiones\n", this->pkg_name.c_str(),
	       zipIndex, zipTotal, plan.targets.size(), getHumanReadableBytes(plan.uncompressedBytes(idx)).c_str(), conns);

	// zips adicionales: si el manifest lo genero el programa, se agregan sus archivos para que
	// tambien se borren al desinstalar (se anota ANTES de bajar: si se corta a medias, lo ya
	// escrito igual queda registrado)
	if (!isBase)
	{
		std::vector<std::string> names, dirNames;
		for (const auto& en : idx.entries)
		{
			if (!en.isDir())
				names.push_back(en.name);
			else if (!badPath(en.name))
				dirNames.push_back(en.name);
		}
		// carpetas vacias del zip: se crean siempre y, si el manifest es automatico, se listan
		for (const auto& d : emptyDirsOf(names, dirNames))
		{
			names.push_back(d);
			emptyDirs.push_back(std::string(ROOT_PATH) + d);
		}
		const std::string mPath = pkg_path + this->pkg_name + "/manifest.install";
		std::string merged;
		if (autoManifestAppend(mPath, names, merged) && !writeSmall(mPath, merged))
			printf("--> AVISO: no se pudo agregar el zip %d al manifest\n", zipIndex);
	}

	zipdirect::Options opt;
	opt.progress = [](double p) {
		if (networking_callback != nullptr)
			networking_callback(nullptr, p);
	};
	opt.openForWrite = [](const std::string& p) { return libgetOpenForWrite(p); };
	opt.makeDir = [](const std::string& d) {
		g_libget_created.beforeDir(d);
		CreateSubfolder(d);
	};
	for (std::string d : emptyDirs)
	{
		while (!d.empty() && d.back() == '/')
			d.pop_back();
		if (!d.empty())
		{
			g_libget_created.beforeDir(d);
			CreateSubfolder(d);
		}
	}

	zipdirect::Stats st;
	std::string why;
	const zipdirect::Result res = zipdirect::run(src, idx, plan, opt, st, why);

	g_xfer.dirNetBytes += st.netBytes;
	g_xfer.dirFiles += st.files;
	g_xfer.dirBytes += st.bytes;
	g_xfer.dirSeconds += st.seconds;
	g_xfer.dirInflateMs += st.inflateMs;
	g_xfer.dirOpenMs += st.openMs;
	g_xfer.dirWriteMs += st.writeMs;
	g_xfer.dirCloseMs += st.closeMs;
	g_xfer.dirRetries += st.retries;
	g_xfer.dirConnSec += st.connSec;
	g_xfer.dirWorkSec += st.workSec;
	if (st.maxConns > g_xfer.dirConnsMax)
		g_xfer.dirConnsMax = st.maxConns;

	switch (res)
	{
	case zipdirect::Result::Ok:
		break;
	case zipdirect::Result::Cancelled:
		return DIRECT_STOP;
	case zipdirect::Result::Disk:
		return stop("No se pudo escribir en la SD: " + why + "\nRevisa que la SD no este llena, bloqueada ni dañada.");
	case zipdirect::Result::Network:
	case zipdirect::Result::Data:
	default:
		// a medias: lo ya escrito se sobreescribe al repetir con el camino normal
		return classic("fallo a mitad de la instalacion (" + why + "), se repite con la descarga normal");
	}

	// Verificacion: cada archivo del plan debe existir en la SD con el tamano correcto.
	// (el contenido ya se verifico por CRC al escribirlo; esto detecta archivos que faltan)
	{
		size_t bad = 0;
		std::string sample;
		for (const auto& kv : plan.targets)
		{
			const std::uint64_t want = idx.entries[kv.first].usize;
			for (const auto& dst : kv.second)
			{
				struct stat sb = {};
				if (stat(dst.c_str(), &sb) != 0 || (std::uint64_t)sb.st_size != want)
				{
					printf("--> VERIFICACION: falta o tamano distinto: %s\n", dst.c_str());
					if (++bad <= 5)
						sample += (sample.empty() ? "" : "\n") + dst;
				}
			}
		}
		if (bad > 0)
			return stop("La verificacion encontro " + std::to_string(bad) + " archivo(s) faltantes o incompletos en la SD, por ejemplo:\n" + sample);
	}
	if (missingInZip > 0)
	{
		printf("--> AVISO: %zu archivo(s) del manifest no estan en el zip\n", missingInZip);
		this->runtime_install_status = "AVISO: " + std::to_string(missingInZip) +
		                               " archivo(s) listados en manifest.install no existen en el zip y NO se instalaron, por ejemplo:\n" + missingSample;
	}

	// archivos que estaban en el manifest anterior y ya no estan en el nuevo
	for (const auto& path : existing_package_paths)
	{
		if (incoming_package_paths.find(path) != incoming_package_paths.end())
			continue;
		if (!path.empty() && path.back() == '/')
		{
			// carpeta listada que ya no esta en el manifest nuevo: solo se borra si sigue vacia
			std::string d = path;
			while (!d.empty() && d.back() == '/')
				d.pop_back();
			if (!d.empty())
				rmdir(d.c_str());
		}
		else
			std::remove(path.c_str());
	}

	this->runtime_used_direct = true;
	printf("--> Instalacion directa terminada: %llu archivos en %.1f s\n", (unsigned long long)st.files, st.seconds);
	return DIRECT_DONE;
#endif
}

bool Package::installExtraZip(const std::string& pkg_path, const std::string& tmp_path, int zipIndex, int zipTotal)
{
	if (getExtraZipUrl(zipIndex).empty())
		return true; // no existe ese zip, nada que hacer

	printf("Going to install zip %d/%d for %s\n", zipIndex, zipTotal, this->pkg_name.c_str());

	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_INSTALLING, zipIndex, zipTotal);

	// forzar redibujado inmediato del texto de estado
	if (networking_callback != nullptr)
		networking_callback(nullptr, 0.0);  // resetea la barra a 0% al iniciar extraccion

	std::string downloadedFilePath = tmp_path + this->pkg_name + "_" + std::to_string(zipIndex) + ".zip";

	struct ZipGuard {
		const std::string& path;
		~ZipGuard() { std::remove(path.c_str()); }
	} zipGuard{ downloadedFilePath };

	struct stat sbuff = {};
	stat(downloadedFilePath.c_str(), &sbuff);
	if (sbuff.st_size == 0)
	{
		printf("--> ERROR: Downloaded file %d is empty\n", zipIndex);
		return false;
	}

	UnZip HomebrewZip(downloadedFilePath);
	if (!HomebrewZip.IsValid())
	{
		printf("--> ERROR: Downloaded file %d is not a valid zip\n", zipIndex);
		return false;
	}

	// si el manifest del zip 1 lo genero el programa (no traia uno), se agregan los archivos de este
	// zip para que tambien se borren al desinstalar; un manifest.install propio nunca se modifica
	{
		const std::string mPath = std::string(pkg_path) + this->pkg_name + "/manifest.install";
		std::string merged;
		std::vector<std::string> zipNames = HomebrewZip.PathDump();
		// carpetas vacias del zip: se crean siempre y, si el manifest es automatico, se listan
		for (const auto& d : emptyDirsOf(zipNames, HomebrewZip.DirDump()))
		{
			zipNames.push_back(d);
			std::string full = std::string(ROOT_PATH) + d;
			while (!full.empty() && full.back() == '/')
				full.pop_back();
			if (!full.empty())
			{
				g_libget_created.beforeDir(full);
				CreateSubfolder(full);
			}
		}
		if (autoManifestAppend(mPath, zipNames, merged))
		{
			std::ofstream mf(mPath);
			mf << merged;
			mf.close();
			if (!mf)
				printf("--> AVISO: no se pudo agregar el zip %d al manifest\n", zipIndex);
		}
	}

	// extraer todo directo
	if (HomebrewZip.ExtractAllWithProgress(ROOT_PATH) != 0)
		return false; // cancelado por el usuario o fallo la extraccion de un archivo

	printf("--> Zip %d installed for %s\n", zipIndex, this->pkg_name.c_str());
	return true;
}

// ---------------------------------------------------------------------------
// Actualizacion incremental ("actualizacion" en repo.json)
//
// El zip de actualizacion trae SOLO los archivos que cambiaron, mas:
//   - info.json         (con la version nueva)
//   - manifest.install  (con TODOS los componentes del paquete, no solo los nuevos)
//
// Los archivos que aparecen en el manifest nuevo pero no vienen en el zip se
// consideran sin cambios y se dejan como estan en la SD.
// ---------------------------------------------------------------------------
bool Package::downloadUpdateZip(std::string_view tmp_path) const
{
	if (this->update_url.empty())
		return false;

	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_DOWNLOADING, 1, 1);

	printf("--> Downloading update zip for %s\n", this->pkg_name.c_str());

	std::string downloadPath = std::string(tmp_path) + this->pkg_name + "_upd.zip";

	// never resume an old partial: always start clean
	std::remove(getMetadataPath(downloadPath).c_str());
	std::remove(downloadPath.c_str());

	download_metadata_t metadata = {};
	bool success = downloadFileToDiskWithMetadata(this->update_url, downloadPath, false, &metadata);

	// cancelado por el usuario: se borra lo descargado a medias (no se reanuda)
	if (!success && libget_cancelled())
	{
		std::remove(downloadPath.c_str());
		std::remove(getMetadataPath(downloadPath).c_str());
		return false;
	}
	if (!success)
		std::remove(downloadPath.c_str());

	return success;
}

int Package::installUpdate(const std::string& pkg_path, const std::string& tmp_path)
{
	printf("Going to install the update zip for %s\n", this->pkg_name.c_str());

	// si la actualizacion no se puede aplicar NO se descargan los zips completos
	// (si el repo trae "actualizacion", actualizar usa solo eso): se guarda el motivo
	// para mostrarlo al usuario
	auto fb = [this](const char* why) {
		this->runtime_install_status = std::string("No se pudo aplicar la actualizacion:\n") + why;
		return UPDATE_FALLBACK;
	};

	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_ANALYZING, 1, 1);
	if (networking_callback != nullptr)
		networking_callback(nullptr, 1.0);

	const std::string zipPath = tmp_path + this->pkg_name + "_upd.zip";

	// delete the downloaded zip when we leave, whatever happens
	struct ZipGuard
	{
		const std::string& path;
		~ZipGuard() { std::remove(path.c_str()); }
	} zipGuard{ zipPath };

	struct stat sbuff = {};
	if (stat(zipPath.c_str(), &sbuff) != 0 || sbuff.st_size == 0)
	{
		printf("--> Update zip is missing or empty\n");
		return fb("El archivo de actualizacion no se descargo bien (vacio o inexistente).");
	}

	const std::string pkgDir = pkg_path + this->pkg_name + "/";
	const std::string manifestPath = pkgDir + "manifest.install";
	const std::string infoPath = pkgDir + "info.json";
	// the new files are written next to the real ones and only swapped in at the very end,
	// so a bad update zip never leaves the package with a half-new manifest/version
	const std::string newManifestPath = manifestPath + ".new";
	const std::string newInfoPath = infoPath + ".new";

	auto cleanupStaging = [&]()
	{
		std::remove(newManifestPath.c_str());
		std::remove(newInfoPath.c_str());
	};

	// we can only update something that is installed (and knows its files)
	Manifest oldManifest(manifestPath, ROOT_PATH);
	if (!oldManifest.isValid())
	{
		printf("--> No valid installed manifest, cannot apply an incremental update\n");
		return fb("El componente instalado no tiene un manifest valido, asi que no se puede aplicar la actualizacion.");
	}

	UnZip zip(zipPath);
	if (!zip.IsValid())
	{
		printf("--> Update file is not a valid zip (server error page?)\n");
		return fb("El archivo de actualizacion no es un zip valido.");
	}

	if (zip.ExtractFile("manifest.install", newManifestPath) != 0 || zip.ExtractFile("info.json", newInfoPath) != 0)
	{
		printf("--> Update zip must contain manifest.install and info.json\n");
		cleanupStaging();
		return fb("El zip de actualizacion debe incluir manifest.install e info.json.");
	}

	Manifest newManifest(newManifestPath, ROOT_PATH);
	if (!newManifest.isValid())
	{
		printf("--> Update zip has an invalid manifest.install\n");
		cleanupStaging();
		return fb("El manifest.install del zip de actualizacion no es valido.");
	}

	// the version inside the new info.json must be the one the repo advertises,
	// otherwise the package would keep showing "update available" forever
	{
		std::ifstream ifs(newInfoPath.c_str());
		rapidjson::IStreamWrapper isw(ifs);
		rapidjson::Document doc;
		rapidjson::ParseResult ok = doc.ParseStream(isw);
		std::string newVersion;
		if (ok && doc.IsObject() && doc.HasMember("version") && doc["version"].IsString())
			newVersion = doc["version"].GetString();

		if (newVersion != this->version)
		{
			printf("--> Update zip version (%s) doesn't match the repo version (%s)\n", newVersion.c_str(),
				   this->version.c_str());
			cleanupStaging();
			return fb("La version dentro del zip de actualizacion no coincide con la del repositorio.");
		}
	}

	auto infoMap = zip.GetPathToFilePosMapping();

	// the file of the "instalacion" order (.nsp/.nsz/.xci) is deleted from the SD
	// right after it is installed, so it is never "already on the SD card"
	std::vector<std::string> installFilePaths;
	for (const auto& nsp : this->install_nsps)
	{
		std::string rel = nsp;
		while (!rel.empty() && rel.front() == '/')
			rel.erase(0, 1);
		installFilePaths.push_back(std::string(ROOT_PATH) + rel);
	}

	// los archivos del manifest nuevo que no vienen en este zip se dan por "sin
	// cambios" y se esperan ya en la SD. Si alguno no esta, NO se aborta (ya no hay
	// descarga completa de respaldo, y un manifest con una ruta que nunca existio no
	// debe bloquear la actualizacion): se anota para avisar al terminar.
	std::vector<std::string> missingOnSd;
	for (const auto& entry : newManifest.getEntries())
	{
		if (entry.operation != MEXTRACT && entry.operation != MUPDATE && entry.operation != MGET)
			continue;
		if (infoMap.find(entry.zip_path) != infoMap.end())
			continue;
		if (std::find(installFilePaths.begin(), installFilePaths.end(), entry.path) != installFilePaths.end())
			continue; // already installed and deleted: nothing to check

		struct stat fileStat = {};
		if (stat(entry.path.c_str(), &fileStat) != 0)
		{
			printf("--> File [%s] is listed in the new manifest but is neither in the update zip nor on the SD card\n",
				   entry.path.c_str());
			missingOnSd.push_back(entry.zip_path); // solo para el registro de la consola
		}
	}

	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_INSTALLING, 1, 1);

	const auto& entries = newManifest.getEntries();
	int i = 0;
	for (const auto& entry : entries)
	{
		if (libget_cancelled())
		{
			cleanupStaging(); // el manifest/info.json instalados no se tocaron
			return UPDATE_CANCELLED;
		}

		if (networking_callback != nullptr)
			networking_callback(nullptr, (double)(i + 1) / (double)entries.size());
		i++;

		auto found = infoMap.find(entry.zip_path);
		if (found == infoMap.end())
			continue; // unchanged, keep the file that is already installed

		int resp = 0;
		switch (entry.operation)
		{
		case MEXTRACT:
		case MUPDATE:
			resp = zip.Extract(entry.path, found->second);
			break;
		case MGET:
		{
			struct stat fileStat = {};
			if (stat(entry.path.c_str(), &fileStat) != 0)
				resp = zip.Extract(entry.path, found->second);
			break;
		}
		default:
			break;
		}

		if (resp == -9)
		{
			cleanupStaging();
			return UPDATE_CANCELLED;
		}
		if (resp < 0)
		{
			printf("--> Some issue happened while applying the update! Error: %d\n", resp);
			cleanupStaging();
			return UPDATE_FAILED;
		}
	}

	// NOTE: files of the old version that are not in the new manifest are left
	// alone on purpose (an incremental update never deletes anything).

	// swap in the new manifest first and info.json (the version marker) last
	std::remove(manifestPath.c_str());
	if (rename(newManifestPath.c_str(), manifestPath.c_str()) != 0)
	{
		printf("--> Could not write the new manifest\n");
		cleanupStaging();
		return UPDATE_FAILED;
	}
	std::remove(infoPath.c_str());
	if (rename(newInfoPath.c_str(), infoPath.c_str()) != 0)
	{
		printf("--> Could not write the new info.json\n");
		cleanupStaging();
		return UPDATE_FAILED;
	}

	this->manifest = Manifest(manifestPath, ROOT_PATH);
	printf("--> Incremental update applied for %s\n", this->pkg_name.c_str());

	return UPDATE_OK;
}

// ---------------------------------------------------------------------------
// Actualizacion incremental en modo directo: igual que installUpdate(), pero el zip de
// actualizacion se instala MIENTRAS se baja (por rangos), sin guardarlo en la SD.
// Devuelve UPDATE_NOT_DIRECT si no se pudo usar el modo directo y hay que hacerlo con
// downloadUpdateZip() + installUpdate() (el camino de siempre).
// ---------------------------------------------------------------------------
int Package::installUpdateDirect(const std::string& pkg_path)
{
#if !HBS_DIRECT_INSTALL
	(void)pkg_path;
	return UPDATE_NOT_DIRECT;
#else
	auto notDirect = [&](const std::string& why) {
		printf("--> Actualizacion directa no usada: %s\n", why.c_str());
		if (g_xfer.dirNote.empty())
			g_xfer.dirNote = why;
		return (int)UPDATE_NOT_DIRECT;
	};
	// mismo mensaje que el camino normal cuando el zip de actualizacion no se puede aplicar
	auto fb = [this](const char* why) {
		this->runtime_install_status = std::string("No se pudo aplicar la actualizacion:\n") + why;
		return (int)UPDATE_FALLBACK;
	};

	if (this->update_url.empty())
		return UPDATE_NOT_DIRECT;
	if (!libgetDirectInstallEnabled())
		return notDirect("desactivada (directo=0 en extraccion.cfg)");
	if (libget_download_connections <= 1)
		return notDirect("esta plataforma no usa conexiones en paralelo");
	if (libget_cancelled())
		return UPDATE_CANCELLED;

	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_ANALYZING, 1, 1);
	if (networking_callback != nullptr)
		networking_callback(nullptr, 1.0);

	int conns = libgetDirectConnections();
	if (conns <= 0)
		conns = 8;
	nspinstall::HttpByteSource src(this->update_url, conns);
	std::string err;
	if (!src.OpenByRangeProbe(err))
		return notDirect(err);

	zipdirect::Index idx;
	if (!zipdirect::readIndex(src, src.Size(), idx))
		return notDirect("no se pudo leer el indice del zip: " + idx.why);
	if (libget_cancelled())
		return UPDATE_CANCELLED;

	const std::string pkgDir = pkg_path + this->pkg_name + "/";
	const std::string manifestPath = pkgDir + "manifest.install";
	const std::string infoPath = pkgDir + "info.json";
	const std::string newManifestPath = manifestPath + ".new";
	const std::string newInfoPath = infoPath + ".new";
	auto cleanupStaging = [&]() {
		std::remove(newManifestPath.c_str());
		std::remove(newInfoPath.c_str());
	};

	Manifest oldManifest(manifestPath, ROOT_PATH);
	if (!oldManifest.isValid())
		return fb("El componente instalado no tiene un manifest valido, asi que no se puede aplicar la actualizacion.");

	long mi = idx.find("manifest.install");
	long ji = idx.find("info.json");
	if (mi < 0 || ji < 0)
		return fb("El zip de actualizacion debe incluir manifest.install e info.json.");

	std::string mBytes, jBytes, why;
	if (!zipdirect::readEntryBytes(src, idx, idx.entries[(size_t)mi], mBytes, 8u << 20, why) ||
	    !zipdirect::readEntryBytes(src, idx, idx.entries[(size_t)ji], jBytes, 8u << 20, why))
		return notDirect("no se pudo leer manifest/info del zip: " + why);

	// la version dentro del info.json debe ser la que anuncia el repo
	{
		rapidjson::Document doc;
		doc.Parse(jBytes.c_str());
		std::string newVersion;
		if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("version") && doc["version"].IsString())
			newVersion = doc["version"].GetString();
		if (newVersion != this->version)
			return fb("La version dentro del zip de actualizacion no coincide con la del repositorio.");
	}

	if (!directWriteSmall(newManifestPath, mBytes) || !directWriteSmall(newInfoPath, jBytes))
	{
		cleanupStaging();
		this->runtime_install_status = "No se pudo escribir en la SD.\nRevisa que la SD no este llena ni protegida.";
		return UPDATE_FAILED;
	}

	Manifest newManifest(newManifestPath, ROOT_PATH);
	if (!newManifest.isValid())
	{
		cleanupStaging();
		return fb("El manifest.install del zip de actualizacion no es valido.");
	}

	// plan: solo lo que viene en el zip (lo demas se da por "sin cambios")
	zipdirect::Plan plan;
	for (const auto& entry : newManifest.getEntries())
	{
		const long ei = idx.find(entry.zip_path);
		if (ei < 0)
			continue;
		const zipdirect::Entry& en = idx.entries[(size_t)ei];

		bool want = false;
		switch (entry.operation)
		{
		case MEXTRACT:
		case MUPDATE:
			want = true;
			break;
		case MGET:
		{
			struct stat sb = {};
			want = (stat(entry.path.c_str(), &sb) != 0);
			break;
		}
		default:
			break;
		}
		if (!want || en.isDir())
			continue;
		if (!en.unsupported.empty())
		{
			cleanupStaging();
			return notDirect("archivo no compatible en el zip: " + en.unsupported);
		}
		if (directBadPath(entry.path))
		{
			cleanupStaging();
			return notDirect("ruta de destino no valida");
		}
		plan.add((size_t)ei, entry.path);
	}

	// espacio en la SD (lo que se va a escribir)
	{
		struct statvfs vfs = {};
		if (statvfs(ROOT_PATH, &vfs) == 0)
		{
			const std::uint64_t avail = (std::uint64_t)vfs.f_bavail * (std::uint64_t)vfs.f_frsize;
			const std::uint64_t need = plan.uncompressedBytes(idx) + (8ull << 20);
			if (avail < need)
			{
				cleanupStaging();
				this->runtime_install_status = "No hay espacio suficiente en la SD: se necesitan unos " +
				                               getHumanReadableBytes(need) + " y hay " + getHumanReadableBytes(avail) + " libres.";
				return UPDATE_FAILED;
			}
		}
	}

	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_DIRECT, 1, 1);
	if (networking_callback != nullptr)
		networking_callback(nullptr, 0.0);

	printf("--> Actualizacion directa de [%s]: %zu archivos, %s en la SD, %d conexiones\n", this->pkg_name.c_str(),
	       plan.targets.size(), getHumanReadableBytes(plan.uncompressedBytes(idx)).c_str(), conns);

	zipdirect::Options opt;
	opt.progress = [](double p) {
		if (networking_callback != nullptr)
			networking_callback(nullptr, p);
	};
	opt.openForWrite = [](const std::string& p) { return libgetOpenForWrite(p); };
	opt.makeDir = [](const std::string& d) {
		g_libget_created.beforeDir(d);
		CreateSubfolder(d);
	};

	zipdirect::Stats st;
	const zipdirect::Result res = zipdirect::run(src, idx, plan, opt, st, why);

	g_xfer.dirNetBytes += st.netBytes;
	g_xfer.dirFiles += st.files;
	g_xfer.dirBytes += st.bytes;
	g_xfer.dirSeconds += st.seconds;
	g_xfer.dirInflateMs += st.inflateMs;
	g_xfer.dirOpenMs += st.openMs;
	g_xfer.dirWriteMs += st.writeMs;
	g_xfer.dirCloseMs += st.closeMs;
	g_xfer.dirRetries += st.retries;
	g_xfer.dirConnSec += st.connSec;
	g_xfer.dirWorkSec += st.workSec;
	if (st.maxConns > g_xfer.dirConnsMax)
		g_xfer.dirConnsMax = st.maxConns;

	switch (res)
	{
	case zipdirect::Result::Ok:
		break;
	case zipdirect::Result::Cancelled:
		cleanupStaging();
		return UPDATE_CANCELLED;
	case zipdirect::Result::Disk:
		cleanupStaging();
		this->runtime_install_status = "No se pudo escribir en la SD: " + why + "\nRevisa que la SD no este llena, bloqueada ni dañada.";
		return UPDATE_FAILED;
	case zipdirect::Result::Network:
	case zipdirect::Result::Data:
	default:
		// a medias: lo ya escrito se sobreescribe al repetir con el camino normal
		cleanupStaging();
		return notDirect("fallo a mitad de la actualizacion (" + why + "), se repite con la descarga normal");
	}

	// igual que installUpdate(): primero el manifest nuevo y al final info.json (marca de version)
	std::remove(manifestPath.c_str());
	if (rename(newManifestPath.c_str(), manifestPath.c_str()) != 0)
	{
		cleanupStaging();
		return UPDATE_FAILED;
	}
	std::remove(infoPath.c_str());
	if (rename(newInfoPath.c_str(), infoPath.c_str()) != 0)
	{
		cleanupStaging();
		return UPDATE_FAILED;
	}

	this->manifest = Manifest(manifestPath, ROOT_PATH);
	this->runtime_used_direct = true;
	printf("--> Actualizacion directa aplicada para %s\n", this->pkg_name.c_str());
	return UPDATE_OK;
#endif
}

void Package::removeTempDownloads(std::string_view tmp_path) const
{
	const std::string base = std::string(tmp_path) + this->pkg_name;
	std::vector<std::string> files = { base + getUrlFileExt(), base + "_upd.zip" };
	for (int i = 2; i <= OPTION_ZIP_INDEX; i++) // incluye el zip de idioma (OPTION_ZIP_INDEX)
		files.push_back(base + "_" + std::to_string(i) + ".zip");
	for (const auto& f : files)
	{
		std::remove(f.c_str());
		std::remove(getMetadataPath(f).c_str());
	}
}

bool Package::writeDirectInstallRecord(const std::string& pkg_path)
{
	const std::string dir = pkg_path + this->pkg_name + "/";
	if (!mkpath(dir))
		return false;

	// Manifest de una sola linea que no es operacion (se ignora): queda valido
	// pero no lista ningun archivo, asi que desinstalar no borra nada de la SD.
	const std::string manifestPath = dir + "manifest.install";
	std::ofstream manifestFile(manifestPath);
	manifestFile << "# instalacion directa (sin archivos en la SD)" << std::endl;
	manifestFile.close();
	if (!manifestFile)
		return false;

	const std::string infoPath = dir + "info.json";
	std::ofstream infoFile(infoPath);
	infoFile << "{\"version\":\"" << this->version << "\"}" << std::endl;
	infoFile.close();
	return static_cast<bool>(infoFile);
}

bool Package::remove(std::string_view pkg_path)
{
	if (libget_status_callback != nullptr)
		libget_status_callback(STATUS_REMOVING, 1, 1);

	// perform an uninstall of the current package, parsing the cached metadata
	std::string ManifestPathInternal = "manifest.install";
	std::string ManifestPath = std::string(pkg_path) + this->pkg_name + "/" + ManifestPathInternal;

	info("HomebrewManager::Delete\n");
	std::unordered_set<std::string> uniq_folders;

	//! Parse the manifest
	info("Parsing the Manifest\n");
	if (!manifest.isValid())
	{
		this->manifest = Manifest(ManifestPath, ROOT_PATH); // Load and parse manifest if not yet done
	}
	if (this->manifest.isValid())
	{
		int i = 0;
		const auto& entries = manifest.getEntries();
		for (const auto& entry : entries)
		{
			if (networking_callback != nullptr) {
				double progress = (double)(i + 1) / (double)entries.size();
				networking_callback(nullptr, progress);
			}
			i++;
			const std::string& DeletePath = entry.path;

			// carpetas listadas en el manifest ("U: ruta/carpeta/"): al desinstalar solo se borran si
			// siguen vacias (rmdir no borra una carpeta con archivos, p. ej. los que genero el programa)
			if (!DeletePath.empty() && DeletePath.back() == '/')
			{
				std::string d = DeletePath;
				while (!d.empty() && d.back() == '/')
					d.pop_back();
				if (!d.empty())
					uniq_folders.insert(d);
				continue;
			}

			// the current directory
			std::string cur_dir = dir_name(DeletePath);
			uniq_folders.insert(cur_dir);

			ManifestOp op = entry.operation;
			if (op != NOP && op != MEXTRACT) // get, upgrade, and local
			{
				info("Removing %s\n", DeletePath.c_str());
				std::remove(DeletePath.c_str());
			}
		}
	}
	else
	{
		printf("--> ERROR: Manifest missing or invalid at %s\n", ManifestPath.c_str());
		return false;
	}

	// sort unique folders from longest to shortest
	std::vector<std::string> folders;
	for (auto& folder : uniq_folders)
	{
		folders.push_back(folder);
	}
	std::sort(folders.begin(), folders.end(), compareLen);

	std::vector<std::string> intermediate_folders;

	// rmdir (only works if folders are empty!) out all uniq dirs...
	std::string fsroot(ROOT_PATH);
	for (auto& folder : folders)
	{
		auto parent = dir_name(folder);
		while (!parent.empty())
		{
			std::cout << "processing... " << parent << "\n";
			if ((uniq_folders.find(parent) == uniq_folders.end()) && (parent.length() > fsroot.length()))
			{
				std::cout << "adding " << parent << "\n";

				// folder not already seen, track it
				uniq_folders.insert(parent);
				intermediate_folders.push_back(parent);
			}
			parent = dir_name(parent);
		}
	}

	// have to re-add these outside of the loop because we can't
	// modify the vector while iterating through it
	for (auto& folder : intermediate_folders)
		folders.push_back(folder);

	// re-sort it
	std::sort(folders.begin(), folders.end(), compareLen);

	for (auto& folder : folders)
	{
		rmdir(folder.c_str());
	}

	printf("--> Removing manifest...\n");

	std::remove(ManifestPath.c_str());
	auto full_pkg_path = std::string(pkg_path) + this->pkg_name;
	std::remove((full_pkg_path + "/info.json").c_str());
	std::remove((full_pkg_path + "/icon.jpg").c_str()); // clean up icon if present
	std::remove((full_pkg_path + "/forwarder.id").c_str()); // registro del forwarder generado (ya borrado en Get::remove)
	std::remove((full_pkg_path + "/icon.png").c_str()); // por si quedo un icono viejo cacheado en png de una version anterior

	rmdir((std::string(pkg_path) + this->pkg_name).c_str());

	// package removed, clean up empty directories
	// TODO: potentially prompt user to remove some known config files for a given package
	// see: https://github.com/vgmoose/get/issues/1
	// remove_empty_dirs(ROOT_PATH, 0);

	printf("--> Homebrew removed\n");

	return true;
}

void Package::updateStatus(const std::string& pkg_path)
{
	// check if the manifest for this package exists
	std::string ManifestPathInternal = "manifest.install";
	std::string ManifestPath = pkg_path + this->pkg_name + "/" + ManifestPathInternal;

	struct stat sbuff = {};
	if (stat(ManifestPath.c_str(), &sbuff) == 0)
	{
		// manifest exists, we are at least installed
		this->status = INSTALLED;

		this->manifest = Manifest(ManifestPath, ROOT_PATH);
	}

	// check for info.json, parse version out of it
	// and compare against the package's to know whether
	// it's an update or not
	std::string jsonPathInternal = "info.json";
	std::string jsonPath = pkg_path + this->pkg_name + "/" + jsonPathInternal;

	if (INSTALLED && stat(jsonPath.c_str(), &sbuff) == 0)
	{
		// pull out the version number and check if it's
		// different than the one on the repo
		std::ifstream ifs(jsonPath.c_str());
		rapidjson::IStreamWrapper isw(ifs);

		if (!ifs.good())
		{
			printf("--> Could not locate %s", jsonPath.c_str());
			this->status = UPDATE; // issue opening info.json, assume update
			return;
		}

		rapidjson::Document doc;
		rapidjson::ParseResult ok = doc.ParseStream(isw);
		std::string tmpVersion;

		if (ok && doc.HasMember("version"))
		{
			const rapidjson::Value& info_doc = doc["version"];
			tmpVersion = info_doc.GetString();
		}
		else
			tmpVersion = "0.0.0";

		this->installed_version = tmpVersion;

		if (tmpVersion != this->version)
			this->status = UPDATE;

		// we're eithe ran update or an install at this point
		return;
	}
	else if (this->status == INSTALLED)
	{
		this->status = UPDATE; // manifest, but no info, always update
		return;
	}

	// if we're down here, and it's not a local package
	// already, it's probably a get package (package was
	// available, but the manifest wasn't installed)
	if (this->status != LOCAL)
		this->status = GET;

	// check for any homebrew that may have been previously installed
	// TODO: see https://github.com/vgmoose/hb-appstore/issues/20
	this->status = this->isPreviouslyInstalled();
}

int Package::isPreviouslyInstalled()
{
	// TODO: check for and scan Switch NRO files
#if defined(__WIIU__)
	// we're on a Wii U, so let's check for any HBL meta.xml files that match this package's name,
	// and if it exists check the version based on that
	// TODO: check for and scan WUHB files
	TiXmlDocument xmlDoc((std::string(ROOT_PATH) + "wiiu/apps/" + this->pkg_name + "/meta.xml").c_str());
	bool xmlExists = xmlDoc.LoadFile();

	if (xmlExists)
	{
		TiXmlElement* appNode = xmlDoc.FirstChildElement("app");
		if (appNode)
		{
			TiXmlElement* node = appNode->FirstChildElement("version");
			if (node && node->FirstChild() && node->FirstChild()->Value())
			{
				// version exists, we should compare the value to the one on the server (this package)
				if (this->version != node->FirstChild()->Value())
					return UPDATE;
				else
					return LOCAL;
			}
		}
	}
#endif

	// since we are appstore and know that what version we're supposed to be, mark us local or updated if needed
	// TODO: make version check here dynamic, and also support other NROs or hint files
	// notice: this means that even if appstore isn't installed but is running, it will show as an update
	if (this->pkg_name == APP_SHORTNAME)
	{
		// it's app store, but wasn't detected as installed
		if (this->version == APP_VERSION)
			return LOCAL;
		else
			return UPDATE;
	}

	return this->status;
}

const char* Package::statusString() const
{
	switch (this->status)
	{
	case LOCAL:
		return "LOCAL";
	case INSTALLED:
		return "INSTALLED";
	case UPDATE:
		return "UPDATE";
	case GET:
		return "GET";
	}
	return "UNKNOWN";
}

const char* Package::statusStringDisplay() const
{
	switch (this->status)
	{
	case LOCAL:
		return "LOCAL";
	case INSTALLED:
		return "INSTALADO";
	case UPDATE:
		return "ACTUALIZAR";
	case GET:
		return "OBTENER";
	}
	return "DESCONOCIDO";
}

std::string Package::getIconUrl() const
{
	// ask the parent repo for the icon url TODO: some fallback?
	if (this->mRepo == nullptr)
	{
		printf("--> ERROR: Parent repo not set for package %s\n", this->pkg_name.c_str());
		return "";
	}
	return this->mRepo->getIconUrl(*this);
}

std::string Package::getBannerUrl() const
{
	return this->mRepo->getUrl() + "/packages/" + this->pkg_name + "/screen.jpg";
}

std::string Package::getScreenShotUrl(int count) const
{
	if (!this->mRepo) {
		return "";
	}
	return this->mRepo->getUrl() + "/packages/" + this->pkg_name + "/screen" + std::to_string(count) + ".jpg";
}

std::string Package::getManifestUrl() const
{
	if (!this->mRepo) {
		return "";
	}
	return this->mRepo->getUrl() + "/packages/" + this->pkg_name + "/manifest.install";
}
