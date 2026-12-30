#pragma once

// ---------------------------------------------------------------------------
// Instalacion y borrado de forwarders generados en la consola.
// Solo Switch. Todo inline (sin .cpp) para no tocar el Makefile.
//
// El constructor de NCA (ForwarderBuilder.hpp) es un puerto del de Sphaira
// (GPLv3, https://github.com/NaGaa95/sphaira), asi que este conjunto de archivos
// hereda esa licencia.
//
// Requiere que el llamador haya abierto: splInitialize, splCryptoInitialize,
// ncmInitialize, nsInitialize y nsextInitialize (el mismo patron que usa
// AppDetails antes de instalar un NSP).
// ---------------------------------------------------------------------------

#ifdef __SWITCH__

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <switch.h>

#include "CryptoUtils.hpp"
#include "ForwarderBuilder.hpp"
#include "ForwarderIcon.hpp"
#include "ForwarderTemplate.h"
#include "NcmWrapper.hpp"

namespace fwdinstall {

struct Spec
{
	std::string name;     // <- "title"
	std::string author;   // <- "author"
	std::string version;  // <- "version"
	std::string binary;   // <- "binary" (ruta en la SD, con o sin "sdmc:")
	std::string manualTitleId; // "" = generar con prefijo 05
	int bits = 36;        // 32, 36 o 39
	int cores = 3;        // 3 o 4
	std::vector<unsigned char> iconJpeg; // forwarder.jpg tal cual se descargo; se ajusta a 256x256 solo (puede estar vacio)
};

struct Result
{
	bool ok = false;
	bool titleIdGenerated = false;
	std::uint64_t titleId = 0;
	std::string error;   // si ok == false
	std::string warning; // aviso que no impide la instalacion (p. ej. icono invalido)
};

namespace detail {

static inline void sha256Cb(void* out, const void* data, std::size_t len)
{
	sha256CalculateHash(out, data, len);
}

static inline void encryptCb(void* header, std::size_t len, void* user)
{
	nspinstall::EncryptNcaHeader(header, len, *static_cast<nspinstall::HeaderKey*>(user));
}

static inline NcmContentId toId(const std::uint8_t* hash)
{
	NcmContentId id;
	std::memcpy(id.c, hash, sizeof(id.c));
	return id;
}

static inline bool writeNca(nspinstall::ContentStorage& storage, const fwdbuild::Nca& nca, std::string& err)
{
	const NcmContentId id = toId(nca.hash);
	storage.DeletePlaceholder(id);
	if (!storage.CreatePlaceholder(id, nca.data.size()))
	{
		err = "no se pudo reservar espacio para el contenido";
		return false;
	}
	const std::size_t chunk = 0x100000;
	for (std::size_t off = 0; off < nca.data.size(); off += chunk)
	{
		const std::size_t n = std::min(chunk, nca.data.size() - off);
		if (!storage.WritePlaceholder(id, off, nca.data.data() + off, n))
		{
			storage.DeletePlaceholder(id);
			err = "no se pudo escribir el contenido";
			return false;
		}
	}
	// si ya existia un contenido igual (reinstalacion) el registro puede fallar: no es un error
	storage.Register(id, id);
	storage.DeletePlaceholder(id);
	return true;
}

static inline std::string withSdmc(const std::string& binary)
{
	if (binary.compare(0, 5, "sdmc:") == 0)
		return binary;
	if (!binary.empty() && binary[0] == '/')
		return "sdmc:" + binary;
	return "sdmc:/" + binary;
}

} // namespace detail

// Borra un forwarder (contenido + registro). Los errores se ignoran a proposito: si el
// titulo ya no existe, NS devuelve "no encontrado" y es justo lo que queremos.
static inline void remove(std::uint64_t titleId)
{
	if (titleId)
		nsDeleteApplicationCompletely(titleId);
}

static inline Result install(const Spec& spec)
{
	Result r;
	fwdbuild::Crypto crypto;
	crypto.sha256 = detail::sha256Cb;

	fwdbuild::Params p;
	p.name = spec.name;
	p.author = spec.author;
	p.version = spec.version;
	p.nroPath = detail::withSdmc(spec.binary);
	p.addressSpace = spec.bits == 32 ? fwdbuild::kBit32 : spec.bits == 39 ? fwdbuild::kBit39 : fwdbuild::kBit36;
	p.cores = spec.cores;
	p.mainData = fwdtemplate::kMain;
	p.mainSize = sizeof(fwdtemplate::kMain);
	p.npdmData = fwdtemplate::kNpdm;
	p.npdmSize = sizeof(fwdtemplate::kNpdm);

	if (!spec.manualTitleId.empty())
	{
		if (!fwdbuild::parseTitleId(spec.manualTitleId, p.titleId))
		{
			r.error = "Title ID del forwarder no valido: " + spec.manualTitleId;
			return r;
		}
	}
	else
	{
		p.titleId = fwdbuild::generatedTitleId(crypto, p.nroPath);
		r.titleIdGenerated = true;
	}
	r.titleId = p.titleId;

	if (!spec.iconJpeg.empty())
	{
		std::string why;
		if (!fwdicon::normalize(spec.iconJpeg, p.icon, why))
			r.warning = "forwarder.jpg no se uso: " + why;
	}
	else
	{
		r.warning = "no se encontro forwarder.jpg; el forwarder queda sin icono";
	}

	nspinstall::HeaderKey key;
	if (!nspinstall::DeriveHeaderKey(key))
	{
		r.error = "no se pudo derivar la clave de cabecera";
		return r;
	}
	crypto.encryptHeader = detail::encryptCb;
	crypto.user = &key;

	fwdbuild::Built built;
	if (!fwdbuild::build(p, crypto, built, r.error))
		return r;

	// limpiar una version anterior del mismo titulo (reinstalacion/actualizacion)
	nsDeleteApplicationCompletely(built.titleId);
	if (r.titleIdGenerated)
		nsDeleteApplicationCompletely(0x0100000000000000ull | (built.titleId & 0x00FFFFFFFFFFF000ull)); // id antiguo de Sphaira

	{
		nspinstall::ContentStorage storage(NcmStorageId_SdCard);
		if (!storage.IsOpen())
		{
			r.error = "no se pudo abrir el almacenamiento de la SD";
			return r;
		}
		for (const auto& nca : built.ncas)
			if (!detail::writeNca(storage, nca, r.error))
				return r;
	}

	NcmContentMetaKey metaKey;
	std::memset(&metaKey, 0, sizeof(metaKey));
	std::memcpy(&metaKey, built.metaKey.data(), std::min(sizeof(metaKey), built.metaKey.size()));

	{
		nspinstall::ContentMetaDatabase db(NcmStorageId_SdCard);
		if (!db.IsOpen() || !db.Set(metaKey, built.metaDbData.data(), built.metaDbData.size()) || !db.Commit())
		{
			r.error = "no se pudo registrar el forwarder en la base de datos de contenidos";
			return r;
		}
	}

	if (!nspinstall::PushApplicationRecord(built.titleId, NcmStorageId_SdCard, metaKey))
	{
		r.error = "no se pudo agregar el forwarder al menu de inicio";
		return r;
	}
	r.ok = true;
	return r;
}

} // namespace fwdinstall

#endif // __SWITCH__
