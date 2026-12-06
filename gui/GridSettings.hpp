#pragma once

#include <fstream>
#include <string>

// Ajuste de la cuadricula de la lista principal: 3 columnas (normal) o
// 4 columnas (con el menu lateral contraido, 4 -> 5). Se guarda en un
// archivo de texto simple junto a la configuracion de temas.
namespace HBAS::GridSettings
{
	inline bool fourColumns = true; // por defecto: 4 columnas
	// agrupar por letra (A, B, C...) cuando el orden es alfabetico
	inline bool groupByLetters = true; // por defecto: agrupar por letras
	inline bool loaded = false;
	inline const char* PATH = "./.grid_config";

	inline void load()
	{
		if (loaded)
			return;
		loaded = true;

		std::ifstream file(PATH);
		std::string line;
		if (file.is_open() && std::getline(file, line))
		{
			fourColumns = (line == "1");
			if (std::getline(file, line))
				groupByLetters = (line == "1");
		}
	}

	inline void save()
	{
		std::ofstream file(PATH);
		if (file.is_open())
			file << (fourColumns ? "1" : "0") << "\n"
			     << (groupByLetters ? "1" : "0") << "\n";
	}

	inline void toggle()
	{
		load();
		fourColumns = !fourColumns;
		save();
	}

	inline void toggleGroupByLetters()
	{
		load();
		groupByLetters = !groupByLetters;
		save();
	}
}
