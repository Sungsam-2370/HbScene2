#pragma once

// ---------------------------------------------------------------------------
// Modo administrador.
//
// Quien tenga en la SD un archivo llamado "admin" dentro de
// sdmc:/switch/scene_eshop/ (tambien vale "admin.txt", por si el sistema ocultaba
// la extension) ve, ademas de la lista normal, la lista de prueba "admin.json"
// que esta en el SERVIDOR del repo (junto a repo.json). Ver repos/AdminRepo.hpp.
//
// El archivo de la SD solo es la "llave": su contenido no se lee. Quien no lo
// tiene no descarga ni ve nada extra.
// ---------------------------------------------------------------------------

#include <string>
#include <sys/stat.h>

#ifndef HBS_ADMIN_DIR
#define HBS_ADMIN_DIR "sdmc:/switch/scene_eshop/"
#endif

inline bool hbsAdminFileExists()
{
	static const char* const names[] = {"admin", "admin.txt"};
	for (const char* n : names)
	{
		struct stat st = {};
		const std::string path = std::string(HBS_ADMIN_DIR) + n;
		if (stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode))
			return true;
	}
	return false;
}
