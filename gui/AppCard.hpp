#ifndef APP_CARD_H
#define APP_CARD_H

#include "../libs/get/src/Package.hpp"

#include "../libs/chesto/src/RootDisplay.hpp"
#include "../libs/chesto/src/ImageElement.hpp"
#include "../libs/chesto/src/NetImageElement.hpp"
#include "../libs/chesto/src/TextElement.hpp"

class AppList;

class AppCard : public Element
{
public:
	// cardScale: 1.0 = tamano normal; menor a 1 reduce tarjeta, icono y textos
	// proporcionalmente (modo de 4 columnas)
	AppCard(Package& package, AppList* list = nullptr, float cardScale = 1.0f);
	~AppCard();
	void update();
	bool process(InputEvents* event);
	void render(Element* parent);
	void displaySubscreen();
	void handleIconLoad();

	// carga el icono ahora mismo si la tarjeta ya esta (o casi) a la vista
	void preloadIfVisible();

	Package* package;
	AppList* list;
	bool iconFetch = false;

	// the number of which package this is in the list
	int index;

	// app icon
	NetImageElement icon;

private:
	static CST_Color gray, black;

	// factor de escala de la tarjeta (ver constructor)
	float scale = 1.0f;

	// version
	TextElement version;
	// status string
	TextElement status;
	// app name
	TextElement appname;
	// author
	TextElement author;
	// download status icon
	ImageElement statusicon;
	// etiqueta "ADMIN" (solo componentes que vienen de admin.json)
	Element adminBadge;
	TextElement adminText;
	bool showAdminBadge = false;
	// etiqueta "Español" (cuando "license" menciona español)
	Element spanishBadge;
	TextElement spanishText;
	bool showSpanishBadge = false;
};

#endif