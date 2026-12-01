#ifndef GET_H
#define GET_H
#include "./repos/Repo.hpp"
#include "./repos/constants.h"
#include <functional>
#include <optional>
#include <vector>
#include <unordered_set>
#include <unordered_map>

void info(const char* format, ...);

class Get
{
public:
	// constructor takes path to the .get directory, and a fallback default repo url
	Get(
		std::string_view config_dir,
		std::string_view defaultRepo,
		bool performInitialLoad = true,
		std::string defaultRepoType = "get"
	);

	int install(Package& pkg_name, bool resume = false); // download the given package name and manifest data
	// descarga e instala SOLO el zip de un idioma (repo.json: "opciones"), sin tocar el zip base ni las
	// actualizaciones. Quien lo llame debe comprobar antes que el componente esta al dia.
	int installOption(Package& pkg_name, const std::string& url, bool resume = false);
	int remove(Package& pkg_name);	// delete and remove all files for the given package name
	int toggleRepo(Repo& repo);		// enable/disable the specified repo (and write changes)

	std::vector<Package> search(const std::string& query); // return a list of packages matching query
	std::vector<Package> list();							// return a list of all packages
	std::optional<Package> lookup(const std::string& pkg_name);
	void addLocalRepo();
	void removeDuplicates();
	void update();

	// Vuelve a descargar la lista de todos los repos habilitados SIN tocar la lista
	// actual hasta que todo haya llegado bien. Si algun repo falla devuelve false y
	// la lista queda como estaba. beforeSwap se llama justo antes de reemplazar la lista
	// (la interfaz debe soltar ahi sus referencias a los paquetes viejos).
	bool reload(const std::function<void()>& beforeSwap);

	void saveRepos();
	void addAndRemoveReposByURL(
		const std::unordered_map<std::string, std::string>& reposToAdd,
		const std::unordered_set<std::string>& reposToRemove
	);

	// map of word -> list of packages whose info matches that word
	// TODO: this
	// std::map<std::string, std::vector<Package*>>;

	// TODO: add queue functionality
	//	  void enqueue(int count, ...)	// add a number of packages to the download queue
	//	  void downloadAll()			// download all of the queued packages

	// config paths (TODO: replace with a Config class)
	// mRepos_path removed: repos.json is no longer used
	std::string mPkg_path;
	std::string mTmp_path;
	// carpeta de cache de iconos para la lista principal (AppCard), para
	// paquetes instalados o NO. Deliberadamente separada de mPkg_path:
	// LocalRepo::loadPackages() trata CUALQUIER carpeta dentro de
	// packages/ como un paquete instalado (con solo que la carpeta
	// exista, incluso sin info.json), asi que cachear iconos de
	// paquetes no instalados ahi adentro los haria aparecer como
	// instalados por error.
	std::string mIconCache_path;

	[[nodiscard]] const std::vector<std::shared_ptr<Repo>>& getRepos() const
	{
		return repos;
	}
	[[nodiscard]] const std::vector<std::shared_ptr<Package>>& getPackages() const
	{
		return packages;
	}

	void loadRepos();
	int validateRepos() const;
	
	void cancelCurrentOperation() { cancelRequested = true; }
	bool isCancelled() const { return cancelRequested; }
	void resetCancellation() { cancelRequested = false; }
	
private:
	// descarga y aplica el zip de la linea "actualizacion" (devuelve Package::UPDATE_*)
	int runUpdateZip(Package& package);

	// the remote repos and packages
	std::vector<std::shared_ptr<Repo>> repos;
	std::vector<std::shared_ptr<Package>> packages;

	std::string mDefaultRepo;
	std::string mDefaultRepoType;
	
	bool cancelRequested = false;
};
#endif
