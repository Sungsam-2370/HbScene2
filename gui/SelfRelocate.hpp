#pragma once

// ---------------------------------------------------------------------------
// Si el usuario copio el .nro suelto en sdmc:/switch/ (sin su carpeta), se mueve a
// sdmc:/switch/scene_eshop/scene_eshop.nro, que es donde el resto del programa lo espera
// (actualizacion automatica, forwarder, ".get" y ajustes con rutas relativas).
// Tambien se llevan a esa carpeta los datos que la app haya creado junto al .nro
// (".get" y los archivos de ajustes) para no perder componentes instalados ni preferencias.
//
// Seguridad: nunca sobrescribe nada. Si ya hay un .nro en la carpeta, no mueve el archivo;
// si un dato ya existe en la carpeta destino, el de afuera se deja donde esta.
// ---------------------------------------------------------------------------

#if defined(SWITCH)

#include <cstdio>
#include <string>
#include <sys/stat.h>

namespace selfrelocate {

static inline bool exists(const std::string& p)
{
	struct stat st = {};
	return stat(p.c_str(), &st) == 0;
}

// Devuelve true si el .nro se movio. `running` es argv[0]; se actualiza a la ruta nueva.
static inline bool relocateIfNeeded(std::string& running, const std::string& folder, const std::string& nroPath)
{
	std::string p = running;
	if (!p.empty() && p[0] == '/')
		p = "sdmc:" + p;
	const std::string::size_type slash = p.find_last_of('/');
	if (p.rfind("sdmc:/switch/", 0) != 0 || slash == std::string::npos)
		return false;
	// solo si el .nro esta DIRECTO en sdmc:/switch/ (no en otra subcarpeta que el usuario eligio)
	if (p.substr(0, slash) != "sdmc:/switch")
		return false;
	if (p.size() < 5 || p.compare(p.size() - 4, 4, ".nro") != 0)
		return false;
	if (p == nroPath || exists(nroPath))
		return false; // ya hay un .nro en su carpeta: no se toca nada

	mkdir(folder.c_str(), 0777);
	if (std::rename(p.c_str(), nroPath.c_str()) != 0)
	{
		printf("--> No se pudo mover el NRO a %s\n", nroPath.c_str());
		return false;
	}
	printf("--> NRO movido de %s a %s\n", p.c_str(), nroPath.c_str());
	running = nroPath;

	// datos que la app dejo junto al .nro mientras estaba suelto
	for (const char* name : {".get", ".toggle_sound", ".grid_config", ".theme_config_v2"})
	{
		const std::string from = std::string("sdmc:/switch/") + name;
		const std::string to = folder + "/" + name;
		if (exists(from) && !exists(to) && std::rename(from.c_str(), to.c_str()) == 0)
			printf("--> %s movido a %s\n", from.c_str(), to.c_str());
	}
	return true;
}

} // namespace selfrelocate

#endif // SWITCH
