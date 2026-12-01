#pragma once

// ---------------------------------------------------------------------------
// AdminRepo: lista EXTRA de componentes para administradores.
//
// Descarga <repo>/admin.json (mismo formato que repo.json: {"packages":[ ... ]},
// en el mismo servidor y carpeta) SOLO si en la SD existe el archivo "admin"
// (ver AdminMode.hpp). Sus componentes se suman a los del repo normal; si un
// nombre coincide, GANA el de admin.json (asi se prueba una version nueva de un
// componente existente).
//
// Opcional: una clave "url" al principio del archivo cambia de donde salen los
// zips (/zips/<nombre>.zip), iconos y capturas de los componentes que no traen
// "zip_url". Sin ella se usa la misma direccion del repo normal.
//
// Si no hay llave, no hay internet, el servidor no tiene admin.json o esta mal
// escrito, NO pasa nada: no se suma nada (y jamas se marca el repo como fallido,
// para no romper el arranque ni "Recargar lista").
// ---------------------------------------------------------------------------

#include "GetRepo.hpp"
#include "../AdminMode.hpp"
#include "rapidjson/document.h"

class AdminRepo : public GetRepo
{
public:
	explicit AdminRepo(std::string_view defaultUrl)
		: GetRepo("Administrador", defaultUrl, true)
	{
	}

	[[nodiscard]] bool isAdminList() const override { return true; }

	std::vector<std::unique_ptr<Package>> loadPackages() override
	{
		// sin la llave en la SD ni siquiera se hace la consulta
		if (!hbsAdminFileExists())
		{
			this->loaded = true;
			return {};
		}

		auto result = GetRepo::loadPackages();
		this->loaded = true; // un error aqui no debe afectar a la lista normal
		printf("--> [admin] %zu componentes cargados de admin.json\n", result.size());
		return result;
	}

protected:
	const char* jsonFileName() const override { return "admin.json"; }

	bool fetchRepoJson(std::string* response) override
	{
		if (!GetRepo::fetchRepoJson(response))
			return false;

		// "url" opcional de nivel superior (zips / iconos de los que no traen zip_url)
		rapidjson::Document doc;
		doc.Parse(response->c_str());
		if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("url") && doc["url"].IsString() &&
		    doc["url"].GetStringLength() > 0)
		{
			this->url = doc["url"].GetString();
			while (!this->url.empty() && this->url.back() == '/')
				this->url.pop_back();
		}
		return true;
	}
};
