#pragma once

// ---------------------------------------------------------------------------
// Acceso directo (forwarder) de Scene Eshop en el menu principal.
//
// Scene Eshop debe abrirse como aplicacion (modo "full RAM"), asi que al arrancar se
// comprueba si ya existe el forwarder con el Title ID fijo de abajo. La comprobacion es UNA
// consulta a NCM (milisegundos). Solo si no existe se muestra el aviso y se crea.
// Si el usuario ya lo tiene (por ejemplo el que se hizo a mano con nspfwd) no se toca.
//
//   nombre  <- NACP del propio .nro        version <- NACP del propio .nro
//   autor   <- fijo                        icono   <- resin:/res/forwarder.jpg (o .png)
//   NRO     <- sdmc:/switch/scene_eshop/scene_eshop.nro
//   Title ID fijo, 36 bits, 3 nucleos
// ---------------------------------------------------------------------------

#if defined(SWITCH)

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <vector>

#include <switch.h>

#include "../libs/get/src/nspinstall/ForwarderInstall.hpp"
#include "../libs/get/src/nspinstall/NcmWrapper.hpp"
#include "../libs/get/src/nspinstall/ns_ext_ipc.h"
#include "../libs/chesto/src/Element.hpp" // RAMFS
// (MainDisplay.hpp no tiene guardas de inclusion: main.cpp debe incluirlo ANTES que este archivo)

namespace fwdauto {

static constexpr std::uint64_t kTitleId = 0x01FB602DBEA60000ull;
static constexpr const char* kTitleIdText = "01FB602DBEA60000";
static constexpr const char* kNroPath = "sdmc:/switch/scene_eshop/scene_eshop.nro";
static constexpr const char* kAuthor = "Grupo Switch Scene - Luigi";
static constexpr const char* kAttemptsFile = "sdmc:/switch/scene_eshop/forwarder_intentos.txt";
static constexpr int kMaxAttempts = 3; // intentos fallidos antes de dejar de insistir en cada arranque

// true si el forwarder ya existe. Si no se puede consultar NCM se responde "existe" para no
// hacer nada raro: crear el acceso nunca debe estorbar al arranque.
static inline bool isInstalled()
{
	if (R_FAILED(ncmInitialize()))
		return true;
	const bool found = nspinstall::IsTitleInstalled(kTitleId);
	ncmExit();
	return found;
}

// Nombre y version (NACP) del .nro: cabecera NRO0 -> cabecera ASET al final del archivo -> NACP.
static inline bool readNroInfo(const char* path, std::string& name, std::string& version)
{
	FILE* f = fopen(path, "rb");
	if (!f)
		return false;
	bool ok = false;
	do
	{
		std::uint8_t hdr[0x20];
		if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) || std::memcmp(hdr + 0x10, "NRO0", 4) != 0)
			break;
		std::uint32_t nroSize;
		std::memcpy(&nroSize, hdr + 0x18, 4);
		std::uint8_t asset[0x38];
		if (fseek(f, (long)nroSize, SEEK_SET) != 0 || fread(asset, 1, sizeof(asset), f) != sizeof(asset) ||
		    std::memcmp(asset, "ASET", 4) != 0)
			break;
		std::uint64_t nacpOff, nacpSize;
		std::memcpy(&nacpOff, asset + 0x18, 8);
		std::memcpy(&nacpSize, asset + 0x20, 8);
		if (nacpSize < 0x3070)
			break;
		std::vector<char> nacp(0x4000, 0);
		if (fseek(f, (long)(nroSize + nacpOff), SEEK_SET) != 0 || fread(nacp.data(), 1, 0x3070, f) != 0x3070)
			break;
		for (int i = 0; i < 16 && name.empty(); i++) // primer idioma con nombre
		{
			const char* n = nacp.data() + i * 0x300;
			name.assign(n, strnlen(n, 0x200));
		}
		version.assign(nacp.data() + 0x3060, strnlen(nacp.data() + 0x3060, 0x10));
		ok = !name.empty();
	} while (false);
	fclose(f);
	return ok;
}

static inline std::vector<unsigned char> loadIcon()
{
	for (const char* p : {RAMFS "res/forwarder.jpg", RAMFS "res/forwarder.png"})
	{
		FILE* f = fopen(p, "rb");
		if (!f)
			continue;
		std::vector<unsigned char> buf;
		unsigned char tmp[4096];
		size_t n;
		while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0)
			buf.insert(buf.end(), tmp, tmp + n);
		fclose(f);
		if (!buf.empty())
			return buf;
	}
	return {};
}

static inline int readAttempts()
{
	int n = 0;
	if (FILE* f = fopen(kAttemptsFile, "rb"))
	{
		if (fscanf(f, "%d", &n) != 1)
			n = 0;
		fclose(f);
	}
	return n;
}

static inline void writeAttempts(int n)
{
	if (n <= 0)
	{
		std::remove(kAttemptsFile);
		return;
	}
	if (FILE* f = fopen(kAttemptsFile, "wb"))
	{
		fprintf(f, "%d\n", n);
		fclose(f);
	}
}

// Llamar una vez al arrancar, antes del bucle principal.
static inline void ensure(MainDisplay* display)
{
	if (isInstalled())
		return; // caso normal: aqui termina, sin ningun efecto visible

	struct stat st = {};
	if (stat(kNroPath, &st) != 0)
		return; // el .nro no esta en su carpeta de siempre: no hay a que apuntar
	const int attempts = readAttempts();
	if (attempts >= kMaxAttempts)
		return;

	fwdinstall::Spec spec;
	if (!readNroInfo(kNroPath, spec.name, spec.version))
		return;
	spec.author = kAuthor;
	spec.binary = kNroPath;
	spec.manualTitleId = kTitleIdText;
	spec.bits = 36;
	spec.cores = 3;
	spec.iconJpeg = loadIcon();

	writeAttempts(attempts + 1);

	fwdinstall::Result result;
	display->runWithBusyMessage(
		"Scene Eshop",
		"Creando acceso a Scene Eshop en el menú principal, por favor espere un momento",
		[&]() {
			splInitialize();
			splCryptoInitialize();
			ncmInitialize();
			nsInitialize();
			nsextInitialize();
			result = fwdinstall::install(spec);
			nsextExit();
			nsExit();
			ncmExit();
			splCryptoExit();
			splExit();
		});

	if (result.ok)
	{
		writeAttempts(0);
		printf("--> Forwarder de Scene Eshop creado (%016llX)\n", (unsigned long long)result.titleId);
	}
	else
	{
		printf("--> No se pudo crear el forwarder de Scene Eshop: %s\n", result.error.c_str());
		display->showFullscreenPrompt("Scene Eshop",
			"No se pudo crear el acceso en el menú principal:\n" + result.error +
				"\nSe volverá a intentar al abrir el programa.",
			false);
	}
}

} // namespace fwdauto

#endif // SWITCH
