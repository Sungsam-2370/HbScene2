#ifndef INSTALL_QUEUE_H_
#define INSTALL_QUEUE_H_

#include <memory>
#include <string>
#include <vector>

#include "../libs/get/src/Package.hpp"

class AppList;

// ---------------------------------------------------------------------------
// Cola de instalaciones (etapa 1: secuencial, en la pantalla de descarga)
// ---------------------------------------------------------------------------
// Se agregan componentes desde su pantalla de detalles ("Anadir a la cola", Y)
// y se inician desde Herramientas -> "Cola de descargas". Al iniciar, la app
// instala uno tras otro con la misma pantalla de progreso de siempre (ver
// AppDetails::startQueue / queueAdvance). No hay hilos nuevos: mientras la
// cola trabaja no se puede navegar, igual que con una descarga normal.
//
// Este archivo solo guarda el estado (todo inline, sin .cpp, para no tocar el
// Makefile). Se llama InstallQueue y no DownloadQueue porque Chesto ya tiene
// una clase DownloadQueue (la de las imagenes).
// ---------------------------------------------------------------------------
namespace HBAS {
namespace InstallQueue {

// Tope de la cola: el menu de "Quitar" lista todo en una sola pantalla sin scroll.
static const size_t kMaxItems = 8;

struct Item
{
	std::shared_ptr<Package> package; // copia propia: sigue valida aunque la lista se reconstruya
	int option = -1;                  // idioma elegido ("opciones"), -1 si no aplica
};

// kind: 0 = instalado, 1 = fallo, 2 = omitido (sin espacio, etc.)
struct Outcome
{
	std::string title;
	int kind = 0;
	std::string detail;
};

struct State
{
	std::vector<Item> items;           // lo que falta por instalar (el primero es el siguiente)
	std::vector<Outcome> outcomes;     // lo ya terminado en esta tanda
	std::vector<std::shared_ptr<Package>> keepAlive; // paquetes usados en esta tanda (las pantallas guardan punteros)
	Item current;                      // el que se esta instalando ahora
	bool hasCurrent = false;
	bool running = false;
	int total = 0;                     // cuantos habia al iniciar la tanda
	AppList* list = nullptr;
};

inline State& st()
{
	static State s;
	return s;
}

inline size_t count() { return st().items.size(); }

inline int indexOf(const std::string& packageName)
{
	auto& q = st();
	for (size_t i = 0; i < q.items.size(); i++)
		if (q.items[i].package && q.items[i].package->getPackageName() == packageName)
			return (int)i;
	return -1;
}

inline bool contains(const std::string& packageName) { return indexOf(packageName) >= 0; }

inline bool add(const Package& package, int option, AppList* list)
{
	auto& q = st();
	if (q.running || q.items.size() >= kMaxItems || contains(package.getPackageName()))
		return false;
	Item it;
	it.package = std::make_shared<Package>(package);
	it.option = option;
	q.items.push_back(it);
	q.list = list;
	return true;
}

inline void removeAt(size_t i)
{
	auto& q = st();
	if (i < q.items.size())
		q.items.erase(q.items.begin() + (long)i);
}

inline void removeByName(const std::string& packageName)
{
	int i = indexOf(packageName);
	if (i >= 0)
		removeAt((size_t)i);
}

inline void clear()
{
	auto& q = st();
	if (!q.running)
		q.items.clear();
}

// El componente que se estaba por instalar (o se cancelo) vuelve al principio de la cola.
inline void requeueCurrent()
{
	auto& q = st();
	if (q.hasCurrent)
		q.items.insert(q.items.begin(), q.current);
	q.hasCurrent = false;
}

// Recorta un texto a maxChars sin dejar un caracter UTF-8 cortado a la mitad
// (el menu de seleccion no hace scroll ni recorta por si mismo).
inline std::string shortText(const std::string& text, size_t maxChars = 30)
{
	if (text.size() <= maxChars)
		return text;
	std::string t = text.substr(0, maxChars - 3);
	while (!t.empty() && (static_cast<unsigned char>(t.back()) & 0xC0) == 0x80)
		t.pop_back();
	if (!t.empty() && (static_cast<unsigned char>(t.back()) & 0x80))
		t.pop_back();
	return t + "...";
}

inline std::string shortTitle(const Package& p, size_t maxChars = 30)
{
	return shortText(p.getTitle(), maxChars);
}

} // namespace InstallQueue
} // namespace HBAS

#endif
