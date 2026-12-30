#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sys/stat.h>
#include <sys/types.h>
#include <unordered_set>

#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

#include "Get.hpp"
#include "Cancel.hpp"
#include "./repos/GetRepo.hpp"
#include "./repos/AdminRepo.hpp"
#include "./repos/LocalRepo.hpp"
#include "Utils.hpp"

#ifdef SWITCH
#include <switch.h>
#endif

using namespace rapidjson;

bool debug = false;

// ---------------------------------------------------------------------------
// Evita que la consola entre en modo de espera/hibernacion mientras dura
// una descarga o instalacion. Se desactiva el auto-sleep al crear el objeto
// y se reactiva automaticamente al destruirse (sin importar por que salida
// de la funcion ocurra: exito, error temprano, o excepcion).
// ---------------------------------------------------------------------------
struct NoSleepGuard
{
	NoSleepGuard()
	{
#ifdef SWITCH
		appletSetAutoSleepDisabled(true);
#endif
	}
	~NoSleepGuard()
	{
#ifdef SWITCH
		appletSetAutoSleepDisabled(false);
#endif
	}
};

Get::Get(
	std::string_view config_dir,
	std::string_view defaultRepo,
	bool performInitialLoad,
	std::string defaultRepoType
)
	: mDefaultRepo(defaultRepo), mDefaultRepoType(defaultRepoType)
{

	// the path for the get metadata folder
	std::string config_path = std::string(config_dir);

	mPkg_path = std::string(config_path + "packages/");
	mTmp_path = std::string(config_path + "tmp/");
	mIconCache_path = std::string(config_path + "icon_cache/");

	my_mkdir(config_dir.data());
	my_mkdir(mPkg_path.c_str());
	my_mkdir(mTmp_path.c_str());
	my_mkdir(mIconCache_path.c_str());

	this->loadRepos();

	if (performInitialLoad) {
		// load repo info
		this->update();
	}
}

int Get::runUpdateZip(Package& package)
{
	package.runtime_install_status.clear();
	int result = Package::UPDATE_FALLBACK;

	// primero el modo directo (el zip de actualizacion se instala mientras se baja, sin
	// guardarlo en la SD); si no se puede, el camino de siempre
	const int direct = package.installUpdateDirect(mPkg_path);
	if (direct != Package::UPDATE_NOT_DIRECT)
		result = direct;
	else if (package.downloadUpdateZip(mTmp_path))
		result = package.installUpdate(mPkg_path, mTmp_path);
	else if (!libget_cancelled())
	{
		printf("--> Could not download the update zip\n");
		package.runtime_install_status = "No se pudo descargar el archivo de actualizacion.\nRevisa tu conexion e intentalo de nuevo.";
	}

	if (result == Package::UPDATE_CANCELLED)
		libget_cancel_request();
	return result;
}

int Get::install(Package& package, bool resume)
{
	// Evitar que la consola entre en reposo/hibernacion mientras dura
	// toda la descarga e instalacion (se reactiva automaticamente al
	// salir de esta funcion, sin importar el camino de salida)
	NoSleepGuard noSleepGuard;

	package.runtime_used_delta = false;
	package.runtime_used_direct = false;

	// si el usuario cancela (B 5 s): se borran los zips temporales, se limpian los
	// callbacks y se sale sin tocar nada mas (la UI deshace lo ya creado)
	auto wasCancelled = [&]() -> bool {
		if (!libget_cancelled())
			return false;
		package.removeTempDownloads(mTmp_path);
		networking_callback = nullptr;
		networking_callback_data = nullptr;
		printf("--> Operacion cancelada por el usuario para [%s]\n", package.getPackageName().c_str());
		return true;
	};

	// actualizacion incremental: si el paquete ya esta instalado, hay una version
	// nueva y el repo trae la linea "actualizacion", se baja solo el zip con los
	// cambios y NO se descargan los zip_url completos (si el zip no se pudo aplicar
	// se avisa el motivo). Sin linea "actualizacion" (o si "actualizacion_desde" no
	// coincide con la version instalada) se usan los zip_url de siempre.
	if (package.getStatus() == UPDATE && package.canUseUpdateZip())
	{
		printf("--> Trying the incremental update for [%s]\n", package.getPackageName().c_str());

		const int deltaResult = runUpdateZip(package);
		if (wasCancelled())
			return false;

		// Con la linea "actualizacion" (y aplicable a la version instalada) se usa SOLO
		// ese zip: nunca se descargan ademas los zip_url completos. Si no se pudo
		// aplicar, se avisa el motivo en vez de bajar todo otra vez.
		networking_callback = nullptr;
		networking_callback_data = nullptr;
		package.runtime_used_delta = (deltaResult == Package::UPDATE_OK);
		if (deltaResult != Package::UPDATE_FALLBACK)
			update();
		return deltaResult == Package::UPDATE_OK;
	}

	// calcular cuantos zips existen en total para este paquete (1 a Package::MAX_ZIPS)
	const int zipTotal = 1 + package.countExtraZips();

	// instalacion directa: si el servidor admite descarga por rangos, el zip se instala MIENTRAS
	// se baja (sin guardarlo en la SD). Si no se puede, se sigue con el camino de siempre.
	// Con una descarga parcial para reanudar tampoco se usa (la reanudacion es del camino normal).
	const bool tryDirect = !(resume && package.hasPartialDownload(mTmp_path) > 0);
	auto directStop = [&]() {
		networking_callback = nullptr;
		networking_callback_data = nullptr;
		return false;
	};

	int direct1 = tryDirect ? package.installDirect(mPkg_path, 1, zipTotal) : (int)Package::DIRECT_CLASSIC;
	if (wasCancelled())
		return false;
	if (direct1 == Package::DIRECT_STOP)
		return directStop();

	if (direct1 != Package::DIRECT_DONE)
	{
		// found package in a remote server, fetch it
		bool located = package.downloadZip(mTmp_path, nullptr, resume, 1, zipTotal);
		if (wasCancelled())
			return false;

		if (!located)
		{
			// according to the repo list, the package zip file should've been here
			// but we got a 404 and couldn't find it
			printf("--> Error retrieving remote file for [%s] (check network or 404 error?)\n", package.getPackageName().c_str());
			return false;
		}

		// install the package, (extracts manifest, etc)
		const bool baseOk = package.install(mPkg_path, mTmp_path, 1, zipTotal);
		if (wasCancelled())
			return false;
		if (!baseOk)
		{
			// antes el error se ignoraba y la tienda decia "instalado" con archivos faltantes
			if (package.runtime_install_status.empty())
				package.runtime_install_status = "La extraccion fallo: faltan archivos. Revisa el espacio y el estado de la SD e intenta de nuevo.";
			networking_callback = nullptr;
			networking_callback_data = nullptr;
			return false;
		}
	}

	// zips adicionales (2..zipTotal): se descargan e instalan en orden
	for (int n = 2; n <= zipTotal; n++)
	{
		const int directN = tryDirect ? package.installDirect(mPkg_path, n, zipTotal) : (int)Package::DIRECT_CLASSIC;
		if (wasCancelled())
			return false;
		if (directN == Package::DIRECT_STOP)
			return directStop();
		if (directN == Package::DIRECT_DONE)
			continue;

		bool locatedN = package.downloadExtraZip(mTmp_path, nullptr, resume, n, zipTotal);
		if (wasCancelled())
			return false;
		if (!locatedN)
			printf("--> Error retrieving zip %d for [%s]\n", n, package.getPackageName().c_str());
		else
		{
			const bool extraOk = package.installExtraZip(mPkg_path, mTmp_path, n, zipTotal);
			if (wasCancelled())
				return false;
			if (!extraOk)
			{
				package.runtime_install_status = "Fallo la extraccion del zip " + std::to_string(n) + ": faltan archivos.";
				networking_callback = nullptr;
				networking_callback_data = nullptr;
				return false;
			}
		}
	}

	// instalacion nueva (los zips base ya estan): si el repo trae la linea "actualizacion"
	// y lo recien instalado no es ya la version del repo, se baja y aplica ese zip
	// encima. (Un paquete que ya estaba instalado no llega aqui: usa solo la actualizacion.)
	if (!package.getUpdateUrl().empty())
	{
		package.updateStatus(mPkg_path); // lee el info.json recien instalado
		if (package.getStatus() == UPDATE && package.canUseUpdateZip())
		{
			printf("--> Applying the update zip on top of the base install of [%s]\n", package.getPackageName().c_str());
			const int r = runUpdateZip(package);
			if (wasCancelled())
				return false;
			package.runtime_used_delta = (r == Package::UPDATE_OK);
			if (r != Package::UPDATE_OK)
			{
				networking_callback = nullptr;
				networking_callback_data = nullptr;
				update();
				return false;
			}
		}
	}

	printf("--> Downloaded [%s] to sdroot/\n", package.getPackageName().c_str());

	// clear any progress callbacks before updating repo metadata
	extern libget_progress_callback_t networking_callback;
	extern void* networking_callback_data;
	networking_callback = nullptr;
	networking_callback_data = nullptr;

	// update again post-install
	update();
	return true;
}

int Get::installOption(Package& package, const std::string& url, bool resume)
{
	NoSleepGuard noSleepGuard;

	const int idx = Package::OPTION_ZIP_INDEX;
	package.runtime_used_direct = false;
	package.runtime_option_url = url;

	auto finish = [&](bool ok) -> int {
		// si el usuario cancela se borran los temporales; en todo caso se limpian los callbacks
		if (libget_cancelled())
			package.removeTempDownloads(mTmp_path);
		package.runtime_option_url.clear();
		networking_callback = nullptr;
		networking_callback_data = nullptr;
		return ok ? 1 : 0;
	};

	if (url.empty())
		return finish(false);

	printf("--> Installing language zip for [%s]: %s\n", package.getPackageName().c_str(), url.c_str());

	// igual que los zips extra: primero el modo directo (si el servidor admite rangos), si no, descarga + extraccion
	const int direct = package.installDirect(mPkg_path, idx, 1);
	if (libget_cancelled() || direct == Package::DIRECT_STOP)
		return finish(false);
	if (direct == Package::DIRECT_DONE)
		return finish(true);

	if (!package.downloadExtraZip(mTmp_path, nullptr, resume, idx, 1) || libget_cancelled())
	{
		printf("--> Error retrieving language zip for [%s]\n", package.getPackageName().c_str());
		return finish(false);
	}

	const bool ok = package.installExtraZip(mPkg_path, mTmp_path, idx, 1);
	return finish(ok && !libget_cancelled());
}

int Get::remove(Package& package)
{
#ifdef SWITCH
	// forwarder generado por el programa: se borra de la consola antes de quitar el paquete
	// (Package::remove elimina la carpeta del paquete y con ella el registro del title id)
	{
		const std::string idFile = mPkg_path + package.getPackageName() + "/forwarder.id";
		std::string idText;
		if (FILE* f = fopen(idFile.c_str(), "rb"))
		{
			char buf[64] = {};
			size_t n = fread(buf, 1, sizeof(buf) - 1, f);
			fclose(f);
			idText.assign(buf, n);
		}
		if (!idText.empty())
		{
			std::uint64_t tid = strtoull(idText.c_str(), nullptr, 16);
			if (tid != 0)
			{
				if (R_SUCCEEDED(nsInitialize()))
				{
					nsDeleteApplicationCompletely(tid); // si ya no existe, el error se ignora
					nsExit();
				}
				printf("--> Forwarder %016llX eliminado\n", (unsigned long long)tid);
			}
			std::remove(idFile.c_str());
		}
	}
#endif
	package.remove(mPkg_path);
	printf("--> Uninstalled [%s] package\n", package.getPackageName().c_str());
	update();

	return true;
}

int Get::toggleRepo(Repo& repo)
{
	repo.setEnabled(!repo.isEnabled());
	update();
	return true;
}

void Get::addLocalRepo()
{
	repos.push_back(std::make_unique<LocalRepo>(mPkg_path));
	update();
}

void Get::addAndRemoveReposByURL(
	const std::unordered_map<std::string, std::string>& reposToAdd,
	const std::unordered_set<std::string>& reposToRemove
)
{
	size_t reposLen = repos.size();

	bool madeChanges = false;

	repos.erase(std::remove_if(repos.begin(), repos.end(), 
		[reposToRemove](auto curRepo) {
			std::string curUrl = curRepo->getUrl();
			return reposToRemove.find(curUrl) != reposToRemove.end();
		}), repos.end()
	);

	madeChanges = reposLen != repos.size();

	std::unordered_set<std::string> currentUrls;
	for (auto& curRepo : repos) {
		currentUrls.insert(curRepo->getUrl());
	}
	
	for (auto& entry : reposToAdd) {
		auto url = entry.first;
		auto curType = entry.second;
		if (currentUrls.find(url) == currentUrls.end()) {
			// extract domain from url string
			std::string nameSummary;
			size_t start = url.find("//");

			if (start != std::string::npos) {
				nameSummary = url.substr(start + 2);
				size_t end = nameSummary.find("/");
				if (end != std::string::npos) {
					nameSummary = nameSummary.substr(0, end);
				}
			}

			// if nameSummary is still empty, provide a fallback
			if (nameSummary.empty()) {
				nameSummary = "Auto-added from Meta";
			}
			auto newRepo = Repo::createRepo(nameSummary, url, true, curType, "");
			repos.push_back(std::shared_ptr<Repo>(std::move(newRepo)));
		}
	}

	madeChanges = madeChanges || reposLen != repos.size();

	// save the repos to disk, if we've made any changes
	if (madeChanges) {
		saveRepos();
		loadRepos();
	}
}

// Repo persistence is disabled — the default repo URL is hardcoded in the binary.
void Get::saveRepos() {
	// intentionally empty: repos are not written to disk
}

/**
Load any repos from a config file into the repos vector.
**/
void Get::loadRepos()
{
	repos.clear();

	// Repo URL is hardcoded in the binary — no repos.json is read or written.
#if defined(WII) || defined(_3DS) || defined(WII_MOCK)
	auto defaultRepo = GetRepo::createRepo("Default Repo", this->mDefaultRepo, true, this->mDefaultRepoType, mPkg_path);
#else
	auto defaultRepo = std::make_unique<GetRepo>("Default Repo", this->mDefaultRepo, true);
#endif

	repos.push_back(std::move(defaultRepo));
	printf("--> Loaded default repo from binary (no repos.json)\n");

#if defined(SWITCH) && !defined(NETWORK_MOCK)
	// modo administrador: admin.json (si existe) suma una lista extra de componentes.
	// Va DESPUES del repo normal para que, si un nombre se repite, gane el de admin.json.
	// Sin el archivo, este repo no aporta nada.
	repos.push_back(std::make_shared<AdminRepo>(this->mDefaultRepo));
#endif
}

void Get::update()
{
	printf("--> Updating package list\n");
	
	// clear current packages
	packages.clear();

	// fetch recent package list from enabled repos
	int i = 0;
	for (const auto& repo : repos)
	{
		printf("--> Checking repo %s\n", repo->getName().c_str());
		if (repo->isLoaded() && repo->isEnabled())
		{
			printf("--> Repo %s is loaded and enabled\n", repo->getName().c_str());
			if (libget_status_callback != nullptr)
			{
				libget_status_callback(STATUS_RELOADING, i + 1, (int32_t)repos.size());
			}

			for (auto& element : repo->loadPackages())
			{
				element->mRepo = repo;
				element->fromAdmin = repo->isAdminList();
				packages.push_back(std::move(element));
			}
		}
		i++;
	}

	if (libget_status_callback != nullptr)
	{
		libget_status_callback(STATUS_UPDATING_STATUS, 1, 1);
	}

	// remove duplicates, prioritizing later packages over earlier ones
	this->removeDuplicates();

	// check for any installed packages to update their status
	for (const auto& package : packages) {
		package->updateStatus(mPkg_path);
	}
	
	printf("--> Get::update() complete, final package count: %zu\n", packages.size());

	// sort the packages by name
	// TODO: apply other sort orders here, and potentially search filters
	// std::sort(packages.begin(), packages.end(), [](const std::shared_ptr<Package>& a, const std::shared_ptr<Package>& b) {
	// 	return a->getPackageName() < b->getPackageName();
	// });
}

bool Get::reload(const std::function<void()>& beforeSwap)
{
	printf("--> Reloading package list\n");

	// un repo que fallo antes se vuelve a intentar
	for (const auto& repo : repos)
		repo->loaded = true;

	std::vector<std::shared_ptr<Package>> fresh;
	bool allOk = true;
	int i = 0;
	for (const auto& repo : repos)
	{
		if (repo->isEnabled())
		{
			if (libget_status_callback != nullptr)
				libget_status_callback(STATUS_RELOADING, i + 1, (int32_t)repos.size());

			for (auto& element : repo->loadPackages())
			{
				element->mRepo = repo;
				element->fromAdmin = repo->isAdminList();
				fresh.push_back(std::move(element));
			}
			if (!repo->isLoaded())
				allOk = false;
		}
		i++;
	}

	if (!allOk || fresh.empty())
	{
		printf("--> Reload failed, keeping the current list\n");
		return false;
	}

	if (beforeSwap)
		beforeSwap();

	packages = std::move(fresh);
	this->removeDuplicates();
	for (const auto& package : packages)
		package->updateStatus(mPkg_path);

	printf("--> Reload complete, package count: %zu\n", packages.size());
	return true;
}

int Get::validateRepos() const
{
	if (repos.empty())
	{
		printf("--> There are no repos configured!\n");
		return ERR_NO_REPOS;
	}

	return 0;
}

std::vector<Package> Get::list()
{
	// packages is a vector of shared_ptrs, so we need to dereference them
	std::vector<Package> ret;
	for (auto& cur : packages) {
		if (cur != nullptr)
			ret.emplace_back(*cur);
	}
	return ret;
}

std::vector<Package> Get::search(const std::string& query)
{
	// TODO: replace with inverted index for speed
	// https://vgmoose.com/blog/implementing-a-static-blog-search-clientside-in-js-6629164446/

	std::vector<Package> results;
	std::string lower_query = toLower(query);

	for (auto& cur : packages)
	{
		if (cur != nullptr && (toLower(cur->getTitle()).find(lower_query) != std::string::npos || toLower(cur->getAuthor()).find(lower_query) != std::string::npos || toLower(cur->getShortDescription()).find(lower_query) != std::string::npos || toLower(cur->getLongDescription()).find(lower_query) != std::string::npos))
		{
			// matches, add to return vector, and continue
			results.emplace_back(*cur); // add copy to result;
			continue;
		}
	}

	return results;
}

std::optional<Package> Get::lookup(const std::string& pkg_name)
{
	for (auto& cur : packages)
	{
		if (cur && cur->getPackageName() == pkg_name)
		{
			// return copy!
			return *cur;
		}
	}
	return std::nullopt;
}

void Get::removeDuplicates()
{
	std::unordered_set<std::string> packageSet;
	std::unordered_set<std::shared_ptr<Package>> removalSet;

	// going backards, fill out our sets
	// (prioritizes later repo packages over earlier ones, regardless of versioning)
	// TODO: semantic versioning or have a versionCode int that increments every update
	for (int32_t x = (int32_t)packages.size() - 1; x >= 0; x--)
	{
		auto& name = packages[x]->getPackageName();
		if (packageSet.find(name) == packageSet.end())
			packageSet.insert(name);
		else
			removalSet.insert(packages[x]);
	}

	// remove them, if they are in the removal set
	packages.erase(std::remove_if(packages.begin(), packages.end(), [removalSet](auto& p)
					   { return removalSet.find(p) != removalSet.end(); }),
		packages.end());
}

void info(const char* format, ...)
{
	if (!debug) return;
	va_list args;
	va_start(args, format);
	vfprintf(stdout, format, args);
	va_end(args);
}
