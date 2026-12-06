#include "MainDisplay.hpp"
#include "AboutScreen.hpp"
#include "FeedbackCenter.hpp"
#include "ThemeManager.hpp"
#include "FooterStyle.hpp"
#include "ToolsScreen.hpp"
#include "GridSettings.hpp"
#include "main.hpp"
#include "SystemKeyboard.hpp"

#include "../libs/get/src/Utils.hpp"

#include "../libs/chesto/src/RootDisplay.hpp"
#include "../libs/chesto/src/Constraint.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <cstdlib> // std::rand, std::srand
#include <cctype>
#include <ctime>   // std::time

#if defined(SWITCH)
#include <switch.h>
#endif

std::string AppList::sortingDescriptions[TOTAL_SORTS] = {
	// textos fijos en espanol (antes venian de los archivos de idioma, que no
	// siempre tenian bien estas claves y el orden alfabetico no se veia)
	"Orden: recientes",
	"Orden: descargas",
	"Orden: alfabetico (A-Z)",
	"Orden: tamano",
	"Orden: aleatorio"
 };

CST_Color AppList::red = { 0xff, 0, 0, 0xff };
CST_Color AppList::lighterRed = { 0xef, 0x48, 0x48, 0xff };

AppList::AppList(Get* get, Sidebar* sidebar)
	: get(get)			// the main get instance that contains repo info and stuff
	, sidebar(sidebar)	// the sidebar, which will store the currently selected category info
	, quitBtn(i18n("listing.quit"), SELECT_BUTTON, false, FOOTER_BTN_TEXT_SIZE, 0, 1.8f)
	, sortBtn(i18n("listing.adjustsort"), Y_BUTTON, false, FOOTER_BTN_TEXT_SIZE, 0, 1.8f)
	, keyboardBtn("Nueva busqueda", Y_BUTTON, false, FOOTER_BTN_TEXT_SIZE, 0, 1.8f)
	, backspaceBtn("Limpiar busqueda", X_BUTTON, false, FOOTER_BTN_TEXT_SIZE, 0, 1.8f)
	, reloadBtn("Recargar lista", START_BUTTON, false, FOOTER_BTN_TEXT_SIZE, 0, 1.8f)
	, noResults(" ", 24, &HBAS::ThemeManager::textSecondary, false, 700)
	, nowPlayingText(" ", 16, &HBAS::ThemeManager::textPrimary)
#if defined(MUSIC)
	, nowPlayingIcon(RAMFS "res/nowplaying.png")
	, muteBtn(" ", X_BUTTON, false, FOOTER_BTN_TEXT_SIZE, 100, 1.8f)
	, muteIcon(RAMFS "res/mute.png")
	, unmuteIcon(RAMFS "res/unmute.png")
#endif
	, toolsBtn("Herramientas", R_BUTTON, false, FOOTER_BTN_TEXT_SIZE, 0, 1.8f)
{
	HBAS::GridSettings::load();
	appliedFourCols = HBAS::GridSettings::fourColumns;
	appliedGroupByLetters = HBAS::GridSettings::groupByLetters;

	this->x = 400/SCALER - 260/SCALER * hideSidebar;
	sidebar->width = this->x - 35/SCALER; // width of the sidebar is space between edge and applist

	// the offset of how far along scroll'd we are
	this->y = 0;

	// El titulo de la seccion y todos los botones de accion viven fuera del
	// flujo scrolleable: se marcan isAbsolute para que su posicion en
	// pantalla (xAbs/yAbs) se tome directo de su x/y, sin sumar el offset
	// de scroll de esta lista (this->y). Asi el titulo y los botones ya no
	// se mueven cuando se scrollean las tarjetas.
	category.isAbsolute = true;
	sortBlurb.isAbsolute = true;
	novedadesBlurb.isAbsolute = true;
	quitBtn.isAbsolute = true;
	sortBtn.isAbsolute = true;
	keyboardBtn.isAbsolute = true;
	backspaceBtn.isAbsolute = true;
	reloadBtn.isAbsolute = true;
	nowPlayingText.isAbsolute = true;
	toolsBtn.isAbsolute = true;
#if defined(MUSIC)
	nowPlayingIcon.isAbsolute = true;
	muteBtn.isAbsolute = true;
	muteIcon.isAbsolute = true;
	unmuteIcon.isAbsolute = true;
#endif

	// initialize random numbers used for sorting
	std::srand(unsigned(std::time(0)));

	// quit button
	quitBtn.action = []() {
		RootDisplay::mainDisplay->requestQuit();
	};

	// additional buttons
	sortBtn.action = std::bind(&AppList::cycleSort, this);

	// Recargar lista (+): descarga de nuevo repo.json y rehace la lista
	reloadBtn.action = []() {
		((MainDisplay*)RootDisplay::mainDisplay)->reloadList();
	};

	// Abre el menu de Herramientas (Temas / Creditos / Limpieza de
	// cache). El boton fisico R tambien se maneja en
	// MainDisplay::process; el guard de subscreen evita abrir dos veces
	// si ambos detectan la pulsacion en el mismo frame.
	toolsBtn.action = [this]() {
		if (!RootDisplay::subscreen)
			RootDisplay::switchSubscreen(new ToolsScreen(this->get));
	};
	
#if defined(MUSIC)
	muteBtn.action = std::bind(&AppList::toggleAudio, this);
	muteIcon.resize(32, 32);
	unmuteIcon.resize(32, 32);
	nowPlayingIcon.resize(26, 26);
#endif

	// search buttons
	// busqueda: "Nueva busqueda" (Y) abre el teclado del sistema, "Limpiar busqueda" (X) sale
	keyboardBtn.action = [this]() { this->openSearch(); };
	backspaceBtn.action = [this]() { this->clearSearch(); };

	noResults.isAbsolute = true;

	// category text
	category.setSize(28);
	category.setColorPtr(&HBAS::ThemeManager::textCard);

	// subtitulo de Novedades: mismo tamano que el titulo
	novedadesBlurb.setSize(28);
	novedadesBlurb.setColorPtr(&HBAS::ThemeManager::textSecondary);

	// sort mode text
	sortBlurb.setSize(15);
	sortBlurb.setColorPtr(&HBAS::ThemeManager::textSecondary);

	auto myRed = HBAS::ThemeManager::isDarkMode ? lighterRed : red;

#if defined(__WIIU__)
  useBannerIcons = true;
#elif defined(SWITCH)
  // don't use banner icons if we're in applet mode
  // they use up too much memory, and a lot of users only use applet mode
  AppletType at = appletGetAppletType();
  useBannerIcons = (at == AppletType_Application || at == AppletType_SystemApplication);

  if (!useBannerIcons) {
	// applet mode, display a warning
	nowPlayingText.setText(i18n("listing.appletwarning").c_str());
	nowPlayingText.setColor(myRed);
	nowPlayingText.update();
  }
#endif

#ifdef DEBUG_BUILD
	nowPlayingText.setText(i18n("listing.debugwarning").c_str());
	nowPlayingText.constrain(ALIGN_TOP | ALIGN_LEFT, 25);
	nowPlayingText.setWrappedWidth(PANE_WIDTH + 20 / SCALER);
	nowPlayingText.setColor(myRed);
	nowPlayingText.update();
#endif

	// update current app listing
	update();
}

bool AppList::process(InputEvents* event)
{
	bool ret = false;

	// R is the number of cards per row, let's figure it out based on app card size
	// and screen size
	// si se cambio 3/4 columnas desde Herramientas, reconstruir la lista
	if (appliedFourCols != HBAS::GridSettings::fourColumns
		|| appliedGroupByLetters != HBAS::GridSettings::groupByLetters)
	{
		appliedFourCols = HBAS::GridSettings::fourColumns;
		appliedGroupByLetters = HBAS::GridSettings::groupByLetters;
		update();
	}
	R = computeColumns();

	if (event->pressed(ZL_BUTTON) || event->pressed(L_BUTTON))
	{
		hideSidebar = !hideSidebar;
		R = computeColumns();
		this->x = 400/SCALER - 260/SCALER * hideSidebar;
		sidebar->width = this->x - 35/SCALER; // width of the sidebar is space between edge and applist

		// El indicador L de la franja inferior ya no desaparece por
		// completo: Sidebar::setCollapsed() se encarga de dejar el icono
		// visible (contraido o no) y de mostrar/ocultar solo el texto.
		sidebar->setCollapsed(hideSidebar);

		update();
		return true;
	}

	// must be done before keyboard stuff to properly switch modes
	if (event->isTouchDown())
	{
		// remove a highlight if it exists (TODO: same as an above if statement)
		if (this->highlighted >= 0 && this->highlighted < (int)this->elements.size() && this->elements[this->highlighted])
			this->elements[this->highlighted]->elasticCounter = NO_HIGHLIGHT;

		// got a touch, so let's enter touchmode
		this->highlighted = -1;
		this->touchMode = true;
	}

	int origHighlight = this->highlighted;
	auto mainDisplay = (MainDisplay*)RootDisplay::mainDisplay;

	// process some joycon input events
	if (event->isKeyDown())
	{
		if (event->held(A_BUTTON | B_BUTTON | UP_BUTTON | DOWN_BUTTON | LEFT_BUTTON | RIGHT_BUTTON))
		{
			auto currentSelected = this->highlighted;

			// if we were in touch mode, draw the cursor in the applist
			// and reset our position
			if (this->touchMode)
			{
				this->touchMode = false;
				this->highlighted = 0;
				this->y = 0;		 // reset scroll TODO: maintain scroll when switching back from touch mode
				event->keyCode = -1; // we already have the cursor where we want it, no further updates
				ret |= true;
			}

			if (event->held(A_BUTTON) && this->highlighted >= 0 && this->highlighted < this->totalCount)
			{
				this->elements[this->highlighted]->action();
				ret |= true;
			}

			// touchmode is false, but our highlight value is negative
			// (do nothing, let sidebar update our highlight value)
			if (this->highlighted < 0) return false;

			// look up whatever is currently chosen as the highlighted position
			// and remove its highlight
			if (this->elements[this->highlighted])
				this->elements[this->highlighted]->elasticCounter = NO_HIGHLIGHT;

			// if we got a LEFT key while on the left most edge already, transfer to categories
			if (colOf(this->highlighted) == 0 && event->held(LEFT_BUTTON))
			{
				this->highlighted = -1;
				this->sidebar->highlighted = this->sidebar->curCategory;
				mainDisplay->playSFX();
				return true;
			}

			// similarly, prevent a RIGHT from wrapping to the next line
			if (event->held(RIGHT_BUTTON)
				&& (this->highlighted + 1 >= this->totalCount || rowOf(this->highlighted + 1) != rowOf(this->highlighted)))
				return false;

			// adjust the cursor by 1 for left or right
			this->highlighted += -1 * (event->held(LEFT_BUTTON)) + (event->held(RIGHT_BUTTON));

			// arriba/abajo: ir a la fila anterior/siguiente, a la tarjeta de la
			// columna mas cercana (las filas pueden ser mas cortas por los grupos)
			int vertical = (event->held(DOWN_BUTTON) ? 1 : 0) - (event->held(UP_BUTTON) ? 1 : 0);
			if (vertical != 0)
			{
				if ((int)cardRow.size() == this->totalCount)
				{
					int targetRow = rowOf(this->highlighted) + vertical;
					int col = colOf(this->highlighted);
					int best = -1;
					for (int i = 0; i < this->totalCount; i++)
					{
						if (cardRow[i] != targetRow)
							continue;
						if (best < 0 || std::abs(cardCol[i] - col) < std::abs(cardCol[best] - col))
							best = i;
					}
					if (best >= 0)
						this->highlighted = best;
				}
				else
					this->highlighted += R * vertical;
			}

			// don't let the cursor go out of bounds
			if (this->highlighted >= (int)this->elements.size()) this->highlighted = this->elements.size() - 1;

			if (this->highlighted < 0) this->highlighted = 0;
			if (this->highlighted >= (int)this->totalCount) this->highlighted = this->totalCount - 1;

			if (currentSelected != this->highlighted) {
				// we moved the cursor, so play a sound
				mainDisplay->playSFX();
			}
		}
	}

	// always check the currently highlighted piece and try to give it a thick border or adjust the screen
	if (!touchMode && (int)this->elements.size() > this->highlighted && this->highlighted >= 0 && this->elements[this->highlighted])
	{
		// if our highlighted position is large enough, force scroll the screen so that our cursor stays on screen
		Element* curTile = this->elements[this->highlighted];

		// the y-position of the currently highlighted tile, precisely on them screen (accounting for scroll)
		// this means that if it's < 0 or > SCREEN_HEIGHT then it's not visible
		int normalizedY = curTile->y + this->y;

		// zona realmente visible de las tarjetas: entre el titulo (arriba) y la
		// barra inferior (abajo). Antes se usaba la pantalla completa y el
		// cursor podia quedar con el nombre/version detras de la barra.
		const int visibleTop = listClipTop();
		const int visibleBottom = SCREEN_HEIGHT - SIDEBAR_FOOTER_HEIGHT;

		// if we're FAR out of range upwards, speed up the scroll wheel (additive) to get back in range quicker
		if (normalizedY < -200)
			event->wheelScroll += 0.3;

		// far out of range, for bottom of screen
		else if (normalizedY > visibleBottom - curTile->height + 200)
			event->wheelScroll -= 0.3;

		// if we're slightly out of range above, recenter at the top row slowly
		else if (normalizedY < visibleTop + 10)
			event->wheelScroll = 1;

		// special case, scroll when we're on the bottom row of the top of the not-yet-scrolled screen
		else if (this->y == 0 && normalizedY > SCREEN_HEIGHT/2)
			event->wheelScroll -= 0.5;

		// if we're out of range below, recenter at bottom row
		else if (normalizedY + curTile->height > visibleBottom - 20)
			event->wheelScroll = -1;

		// if the card is this close to the top, just set it the list offset to 0 to scroll up to the top
		else if (this->y != 0 && rowOf(this->highlighted) == 0)
			event->wheelScroll = 1;

		if (this->elements[this->highlighted] && this->elements[this->highlighted]->elasticCounter == NO_HIGHLIGHT)
		{
			this->elements[this->highlighted]->elasticCounter = THICK_HIGHLIGHT;
			ret |= true;
		}
	}

	// highlight was modified, we need to redraw
	if (origHighlight != this->highlighted)
		ret |= true;

	ret |= ListElement::process(event);

	if (needsUpdate)
		update();

	return ret;
}

int AppList::listClipTop() const
{
	return std::max(0, std::max(category.y + category.height,
	                            sortBlurb.y + sortBlurb.height) + 8/SCALER);
}

void AppList::render(Element* parent)
{
	if (this->parent == NULL)
		this->parent = parent;

	// sea cual sea la via por la que se movio la lista (arrastre, inercia,
	// cursor, rueda), al soltar siempre queda dentro de los limites
	if (!this->dragging)
		clampScroll();

	// necesario para que this->xAbs/yAbs esten al dia (antes lo hacia
	// super::render() por nosotros); los hijos lo usan como base para
	// calcular su propia posicion en pantalla
	this->recalcPosition(parent);

	// draw a white background, screen dims wide
	CST_Rect dimens = { 0, 0, SCREEN_WIDTH, SCREEN_HEIGHT };
	dimens.x = this->x - 35;

  if (parent != NULL) {
    CST_SetDrawColor(RootDisplay::renderer, HBAS::ThemeManager::background);
    CST_FillRect(RootDisplay::renderer, &dimens);
  }

#if defined(_3DS) || defined(_3DS_MOCK)
	// 3DS no tiene sidebar ni franja inferior: se renderiza todo en un
	// solo pase, igual que antes (recalcPosition ya se hizo mas arriba)
	for (Element* subelement : elements)
		subelement->render(this);
#else
	// Las tarjetas (todo lo que NO es "chrome" fijo: botones/titulo) se
	// recortan para que nunca dibujen encima de la franja inferior al
	// scrollear. El chrome se renderiza aparte, despues, sin recorte y
	// por encima de la franja - por eso nunca queda tapado.
	// Arriba el recorte termina justo debajo del titulo de la seccion, para que
	// las tarjetas que suben al scrollear desaparezcan antes de llegar al texto.
	const int clipTop = listClipTop();
	CST_Rect clip = { dimens.x, clipTop, SCREEN_WIDTH - dimens.x, SCREEN_HEIGHT - SIDEBAR_FOOTER_HEIGHT - clipTop };
	SDL_RenderSetClipRect(RootDisplay::renderer, &clip);
	for (Element* subelement : elements)
		if (!subelement->isAbsolute)
			subelement->render(this);
	SDL_RenderSetClipRect(RootDisplay::renderer, NULL);

	// Porcion derecha de la franja inferior compartida (de aqui hasta el
	// borde de la pantalla). Sidebar dibuja la porcion izquierda con el
	// mismo color y alto (SIDEBAR_FOOTER_HEIGHT); juntas cruzan toda la
	// pantalla sin importar si el menu lateral esta contraido o no.
	CST_Rect footerRect = { dimens.x, SCREEN_HEIGHT - SIDEBAR_FOOTER_HEIGHT, SCREEN_WIDTH - dimens.x, SIDEBAR_FOOTER_HEIGHT };
	CST_SetDrawColor(RootDisplay::renderer, HBAS::ThemeManager::sidebarFooterBg);
	CST_FillRect(RootDisplay::renderer, &footerRect);

	// linea de color en el borde superior de la barra
	CST_Rect footerLineRect = { dimens.x, SCREEN_HEIGHT - SIDEBAR_FOOTER_HEIGHT, SCREEN_WIDTH - dimens.x, SIDEBAR_FOOTER_LINE };
	CST_SetDrawColor(RootDisplay::renderer, FooterStyle::lineColor());
	CST_FillRect(RootDisplay::renderer, &footerLineRect);

	// chrome (titulo arriba + botones abajo): siempre visible, encima de todo
	for (Element* subelement : elements)
		if (subelement->isAbsolute)
			subelement->render(this);
#endif
}

// Titulo en minusculas y sin acentos (a-z), para ordenar y agrupar por letra
// sin que "a" quede despues de "Z" ni "Árbol" lejos de "Arbol".
static std::string foldTitle(const std::string& t)
{
	std::string out;
	out.reserve(t.size());
	for (size_t i = 0; i < t.size(); i++)
	{
		unsigned char c = t[i];
		if (c == 0xC3 && i + 1 < t.size())
		{
			unsigned char d = t[i + 1];
			char base = 0;
			if ((d >= 0x80 && d <= 0x85) || (d >= 0xA0 && d <= 0xA5)) base = 'a';
			else if (d == 0x87 || d == 0xA7) base = 'c';
			else if ((d >= 0x88 && d <= 0x8B) || (d >= 0xA8 && d <= 0xAB)) base = 'e';
			else if ((d >= 0x8C && d <= 0x8F) || (d >= 0xAC && d <= 0xAF)) base = 'i';
			else if (d == 0x91 || d == 0xB1) base = 'n';
			else if ((d >= 0x92 && d <= 0x96) || (d >= 0xB2 && d <= 0xB6)) base = 'o';
			else if ((d >= 0x99 && d <= 0x9C) || (d >= 0xB9 && d <= 0xBC)) base = 'u';
			if (base)
			{
				out += base;
				i++;
				continue;
			}
		}
		out += (char)tolower(c);
	}
	return out;
}

// letra del grupo de un titulo: "A".."Z", o "#" si empieza con numero/simbolo
static std::string groupLetterFor(const std::string& title)
{
	std::string f = foldTitle(title);
	if (!f.empty() && f[0] >= 'a' && f[0] <= 'z')
		return std::string(1, (char)(f[0] - 'a' + 'A'));
	return "#";
}

// orden alfabetico: primero los que empiezan con numero/simbolo ("#"), luego A-Z
static bool alphaLess(const std::string& a, const std::string& b)
{
	std::string fa = foldTitle(a), fb = foldTitle(b);
	bool la = !fa.empty() && fa[0] >= 'a' && fa[0] <= 'z';
	bool lb = !fb.empty() && fb[0] >= 'a' && fb[0] <= 'z';
	if (la != lb)
		return !la;
	return fa < fb;
}

bool AppList::sortCompare(const Package& left, const Package& right)
{
	// handle the supported sorting modes
	switch (sortMode)
	{
		case ALPHABETICAL:
			return alphaLess(left.getTitle(), right.getTitle());
		case POPULARITY:
			return left.getDownloadCount() > right.getDownloadCount();
		case SIZE:
			return left.getDownloadSize() > right.getDownloadSize();
		case RECENT:
			break;
		default:
			break;
	}

	// RECENT sort order is the default view, so it puts updates and installed apps first
	auto statusPriority = [](int status)->int
	{
		switch (status)
		{
			case UPDATE:	return 0;
			case INSTALLED:	return 1;
			case LOCAL:		return 2;
			case GET:		return 3;
		}
		return 4;
	};
	int priorityLeft = statusPriority(left.getStatus());
	int priorityRight = statusPriority(right.getStatus());

	if (priorityLeft == priorityRight)
		return left.getUpdatedAtTimestamp() > right.getUpdatedAtTimestamp();

	return priorityLeft < priorityRight;
}

int AppList::rowOf(int index) const
{
	if (index >= 0 && index < (int)cardRow.size())
		return cardRow[index];
	return R > 0 ? index / R : 0;
}

int AppList::colOf(int index) const
{
	if (index >= 0 && index < (int)cardCol.size())
		return cardCol[index];
	return R > 0 ? index % R : 0;
}

int AppList::computeColumns() const
{
	int cols = (SCREEN_WIDTH - 400) / 260 + hideSidebar;
#if !defined(_3DS) && !defined(_3DS_MOCK) && !defined(WII) && !defined(WII_MOCK)
	if (HBAS::GridSettings::fourColumns)
		cols++; // 3 -> 4 (menu lateral abierto), 4 -> 5 (contraido)
#endif
	return cols;
}

// Escala para que las columnas extra quepan en el mismo espacio: se reparte el
// ancho disponible (menos margen izquierdo y derecho) entre las columnas.
float AppList::computeCardScale() const
{
#if !defined(_3DS) && !defined(_3DS_MOCK) && !defined(WII) && !defined(WII_MOCK)
	if (!HBAS::GridSettings::fourColumns)
		return 1.0f;

	const int cols = computeColumns();
	const int panelW = SCREEN_WIDTH - (400 / SCALER - 260 / SCALER * hideSidebar);
	// objetivo: tarjetas de 208 px; si no caben con un margen minimo de 8 px a
	// cada lado, se achican lo justo para que quepan
	const float usable = (panelW + 35) - 2 * 8 - (cols - 1) * (9.0f / SCALER);
	float s = usable / (cols * 256.0f);
	return s > 208.0f / 256.0f ? 208.0f / 256.0f : s;
#else
	return 1.0f;
#endif
}

int AppList::computeGridLeft() const
{
#if !defined(_3DS) && !defined(_3DS_MOCK) && !defined(WII) && !defined(WII_MOCK)
	if (HBAS::GridSettings::fourColumns)
	{
		const int cols = computeColumns();
		const int cardW = (int)(256 * computeCardScale() + 0.5f);
		const int gap = 9 / SCALER;
		const int content = cols * cardW + (cols - 1) * gap;
		// el fondo de la lista empieza en (x - 35) y llega al borde de la pantalla
		const int panelW = SCREEN_WIDTH - (400 / SCALER - 260 / SCALER * hideSidebar) + 35;
		const int margin = (panelW - content) / 2;
		return margin - 35;
	}
#endif
	return 25;
}

void AppList::update()
{
	if (!get)
		return;

#if defined(_3DS) || defined(_3DS_MOCK)
  R = 3;  // force 3 app cards at time
  this->x = 45; // no sidebar
#endif
#if !defined(_3DS) && !defined(_3DS_MOCK)
	R = computeColumns();
	cardScale = computeCardScale();
	gridLeft = computeGridLeft();
#endif
	// remove elements
	super::removeAll();

	// destroy old elements
	appCards.clear();

	// the current category value from the sidebar
	std::string curCategoryValue = sidebar->currentCatValue();

	// all packages TODO: move some of this filtering logic into main get library
	// if it's a search, do a search query through get rather than using all packages
	auto packages = (sidebar->searchModeActive)
		? get->search(sidebar->searchQuery)
		: get->list();

	// sort the packages
	if (sortMode == RANDOM)
		std::shuffle(packages.begin(), packages.end(), randDevice);
	else
		std::sort(packages.begin(), packages.end(), std::bind(&AppList::sortCompare, this, std::placeholders::_1, std::placeholders::_2));

	// "Novedades" is a special category: instead of filtering by a category name,
	// it shows only the last N packages added/updated (across all categories),
	// selected by update date (descending) and, as a tiebreaker, by the package's
	// "title" (ascending, alphabetical). This selection is independent of
	// whichever sortMode the user currently has active.
	std::vector<Package> novedadesPackages;
	if (curCategoryValue == "_novedades")
	{
		novedadesPackages = get->list();

		// hide themes from novedades (same as "Todos los aportes"), and do it
		// before picking the top N so we don't end up showing fewer than N items
		novedadesPackages.erase(
			std::remove_if(novedadesPackages.begin(), novedadesPackages.end(), [](const Package& pkg) {
				return pkg.getCategory() == "theme";
			}),
			novedadesPackages.end()
		);

		// por fecha (mas reciente primero); en empate se conserva el orden del repo
		// (stable_sort) para que Novedades nunca se vea ordenada alfabeticamente
		std::stable_sort(novedadesPackages.begin(), novedadesPackages.end(), [](const Package& left, const Package& right) {
			return left.getUpdatedAtTimestamp() > right.getUpdatedAtTimestamp();
		});

		if (novedadesPackages.size() > NOVEDADES_COUNT)
			novedadesPackages.erase(novedadesPackages.begin() + NOVEDADES_COUNT, novedadesPackages.end());
	}

	// use the curated "Novedades" list when applicable, otherwise the regular (sorted) package list
	auto& displayPackages = (curCategoryValue == "_novedades") ? novedadesPackages : packages;

	// "Agrupar por letras": solo con orden alfabetico y fuera de "Novedades"
	const bool grouping = HBAS::GridSettings::groupByLetters
		&& sortMode == ALPHABETICAL
		&& curCategoryValue != "_novedades";
	const int LETTER_HEADER_H = 52; // alto reservado para la letra grande de cada grupo
	cardRow.clear();
	cardCol.clear();
	letterHeaders.clear();
	int layoutY = 145, layoutCol = 0, layoutRow = 0, lastCardH = 0;
	std::string lastGroup;

	// add AppCards for the packages belonging to the current category
	for (auto &package : displayPackages)
	{
		if (curCategoryValue == "_misc")
		{
			// if we're on misc, filter out packages belonging to some category
			if (std::find(std::begin(sidebar->cat_value), std::end(sidebar->cat_value), package.getCategory()) != std::end(sidebar->cat_value))
				continue;
		}
		else if (curCategoryValue == "_misjuegos")
		{
			// "Mis juegos": solo lo que el usuario ya tiene instalado
			// (incluye los que tienen una actualizacion pendiente)
			if (package.getStatus() != INSTALLED && package.getStatus() != UPDATE)
				continue;
		}
		else if (!sidebar->searchModeActive && curCategoryValue != "_all" && curCategoryValue != "_novedades")
		{
			// if we're in a specific category, filter out package of different categories
			if (curCategoryValue != package.getCategory())
				continue;
		}

		if (curCategoryValue == "_all" || curCategoryValue == "_novedades")
		{
			// hide themes from all / novedades
			if (package.getCategory() == "theme")
			continue;
		}

		// create and position the AppCard for the package
		appCards.emplace_back(package, this, cardScale);
		AppCard& card = appCards.back();
		card.index = appCards.size() - 1;

		if (grouping)
		{
			std::string group = groupLetterFor(package.getTitle());
			if (group != lastGroup)
			{
				// la fila anterior (si quedo a medias) se cierra y empieza la letra nueva
				if (layoutCol != 0)
				{
					layoutCol = 0;
					layoutRow++;
					layoutY += lastCardH + 15;
				}
				letterHeaders.emplace_back(group, 44, &HBAS::ThemeManager::textPrimary);
				letterHeaders.back().position(gridLeft + 2, layoutY - 8);
				layoutY += LETTER_HEADER_H;
				lastGroup = group;
			}
		}

		card.position(gridLeft + layoutCol * (card.width + 9 / SCALER), layoutY);
		cardRow.push_back(layoutRow);
		cardCol.push_back(layoutCol);
		lastCardH = card.height;
		if (++layoutCol >= R)
		{
			layoutCol = 0;
			layoutRow++;
			layoutY += card.height + 15;
		}

		card.update();
		super::append(&card);

		// las tarjetas que ya quedan a la vista cargan su icono ahora (asi no
		// hay un parpadeo con el icono generico); las demas esperan a estar
		// cerca de la pantalla, ver AppCard::handleIconLoad
		card.preloadIfVisible();
	}
	totalCount = appCards.size();

	// Limite inferior del scroll: la lista solo baja hasta que la ultima fila
	// de tarjetas queda completa justo encima de la barra inferior (antes la
	// barra tapaba parte de las ultimas y no habia tope). Si todo cabe en
	// pantalla no se scrollea.
	{
		int contentBottom = 0;
		if (!appCards.empty())
		{
			// el fondo real de la tarjeta es lo mas bajo entre su alto y sus
			// elementos (icono, nombre, version, estado); asi el texto de abajo
			// nunca queda mas abajo de lo que se calcula
			const AppCard& last = appCards.back();
			int cardBottom = last.height;
			for (const Element* child : last.elements)
				cardBottom = std::max(cardBottom, child->y + child->height);
			contentBottom = last.y + cardBottom + 70/SCALER; // aire extra para ver completo nombre/version
		}
		const int visibleBottom = SCREEN_HEIGHT - SIDEBAR_FOOTER_HEIGHT;
		this->lowerYScroll = std::min(0, visibleBottom - contentBottom);
		clampScroll();
	}

	// add quit button
#if defined(_3DS) || defined(_3DS_MOCK)
	quitBtn.position(SCREEN_WIDTH - quitBtn.width - 5, 20);
#else
	super::append(&quitBtn);
#endif

	// update the view for the current category
	if (sidebar->searchModeActive)
	{
		// botones de la busqueda (el teclado es el del sistema, no se dibuja aqui)
		super::append(&keyboardBtn);

		// category text (busqueda activa)
		category.setText(std::string(i18n("listing.search") + " \"") + sidebar->searchQuery + "\"");
		category.update();
		super::append(&category);

		super::append(&backspaceBtn);

		// busqueda sin resultados: mensaje en lugar de una lista vacia
		if (appCards.empty())
		{
			noResults.setText(std::string("Sin resultados para \"") + sidebar->searchQuery + "\"");
			noResults.update();
			noResults.position(this->x + 40, 200);
			super::append(&noResults);
		}
	}
	else
	{
		// add additional buttons
		super::append(&sortBtn);
#if !defined(_3DS) && !defined(_3DS_MOCK)
		super::append(&reloadBtn); // 3DS no tiene barra inferior
#endif

#if defined(MUSIC)
		auto rootDisplay = RootDisplay::mainDisplay;

		if (rootDisplay->music) {
			super::append(&muteBtn);
			Mix_PausedMusic() ? super::append(&muteIcon) : super::append(&unmuteIcon);
			super::append(&toolsBtn);
		} else {
			super::append(&toolsBtn);
		}
#else
		super::append(&toolsBtn);
#endif

		// category text
		category.setText(sidebar->currentCatName());
		category.update();
		super::append(&category);

		// add the search type next to the category in a gray font
		if (curCategoryValue == "_novedades")
		{
			// Novedades no usa el orden elegido: en su lugar se indica cuantos aportes muestra
			novedadesBlurb.setText("\xC3\x9Altimos " + std::to_string(NOVEDADES_COUNT) + " aportes");
			novedadesBlurb.update();
			super::append(&novedadesBlurb);
		}
		else
		{
			sortBlurb.setText(i18n(sortingDescriptions[sortMode]).c_str());
			sortBlurb.update();
			super::append(&sortBlurb);
		}
	}

	auto rootDisplay = RootDisplay::mainDisplay;

#if defined(MUSIC)
	updateNowPlayingText();

	// now playing text (or applet warning)
	super::append(&nowPlayingText);
#endif

	// Con todos los botones/elementos ya agregados y con su texto final
	// (el ancho del texto puede haber cambiado), se calculan sus posiciones
	// definitivas: titulo arriba fijo, botones abajo en la franja compartida.
	positionChrome();

	// las letras de grupo se agregan AL FINAL (despues de las tarjetas y de todos
	// los botones). Si fueran antes, los botones (por ejemplo "Ajustar orden")
	// cambiarian de posicion en la lista de elementos mientras se procesa su
	// propia pulsacion y el mismo evento los activaria dos veces, saltandose
	// el orden alfabetico.
	for (auto& header : letterHeaders)
		super::append(&header);

	needsUpdate = false;
}

#if defined(MUSIC)
void AppList::tintAudioIcons()
{
	// los iconos de sonido son de un solo color (oscuro); se pintan con el
	// mismo color del texto del tema para que se lean sobre la barra
	// (ahora en gris fijo, mas discreto, para no competir con el boton "X")
	const CST_Color c = { 150, 150, 150, 255 };
	if (iconTinted)
		return;

	muteIcon.loadTinted(RAMFS "res/mute.png", c);
	unmuteIcon.loadTinted(RAMFS "res/unmute.png", c);
	muteIcon.resize(32, 32);
	unmuteIcon.resize(32, 32);

	iconTint = c;
	iconTinted = true;
}

void AppList::updateNowPlayingText()
{
	auto rootDisplay = RootDisplay::mainDisplay;

	if (rootDisplay->music) {
		if (!Mix_PausedMusic()) {
			// music is playing, get the title and artist 
			if (this->musicInfo.size() == 0)
				this->musicInfo = CST_GetMusicInfo(rootDisplay->music);
			const char* title = musicInfo[0].c_str();
			const char* artist = musicInfo[1].c_str();
			const char* album = musicInfo[2].c_str();
			
			// now playing icon, and position
			#if !defined(DEBUG_BUILD)
			nowPlayingText.setText(
				std::string("") + title +
				((artist != std::string("")) ? (std::string(" " + i18n("listing.by") + " ") + artist) : "") +
				((album != std::string("")) ? (std::string(" - ") + album) : "")
			);
			#endif
		} else {
			// no music playing, stop showing music name
			#if !defined(DEBUG_BUILD)
			nowPlayingText.setText(" ");
			#endif
		}
	}

	nowPlayingText.update();
}
#endif

void AppList::positionChrome()
{
	// --- Titulo de la seccion: arriba, fijo, no scrollea con las tarjetas ---
	const int titleX = this->x + 20/SCALER;
	const int titleY = 40/SCALER;
	category.position(titleX, titleY);
	sortBlurb.position(category.x + category.width + 15/SCALER, category.y + 12/SCALER);
	novedadesBlurb.position(category.x + category.width + 15/SCALER, category.y);

#if defined(_3DS) || defined(_3DS_MOCK)
	return; // 3DS no tiene sidebar ni franja inferior (quitBtn ya se posiciono aparte)
#else
	// --- Botones de accion: abajo, en la franja compartida con Sidebar ---
	// centrados en la parte de la barra que queda debajo de la linea superior
	const int footerY = SCREEN_HEIGHT - (SIDEBAR_FOOTER_HEIGHT - SIDEBAR_FOOTER_LINE) / 2 - quitBtn.height / 2;
	const int gap = 10/SCALER;

	// botones sin recuadro: solo icono + texto sobre el fondo de la barra,
	// con colores claros u oscuros segun el fondo del tema activo
	{
		// el texto usa EXACTAMENTE el mismo color que el texto del menu lateral
		// (textPrimary, por puntero: sigue los cambios de tema); los iconos del
		// control se eligen claros u oscuros segun ese mismo color
		const bool light = FooterStyle::iconsLight();
		CST_Color* textColor = &HBAS::ThemeManager::textPrimary;
		quitBtn.setFlat(true, light, textColor);
		sortBtn.setFlat(true, light, textColor);
		keyboardBtn.setFlat(true, light, textColor);
		backspaceBtn.setFlat(true, light, textColor);
		reloadBtn.setFlat(true, light, textColor);
		toolsBtn.setFlat(true, light, textColor);
#if defined(MUSIC)
		muteBtn.setFlat(true, light, textColor);
		tintAudioIcons();
#endif
	}

	// Salir queda fijo en el extremo derecho de la pantalla
	quitBtn.position(SCREEN_WIDTH - quitBtn.width - 20/SCALER, footerY);

	// el resto se acomoda de izquierda a derecha, empezando justo despues
	// de la porcion del footer que dibuja Sidebar
	int nextX = sidebar->width + 20/SCALER;

	if (sidebar->searchModeActive)
	{
		keyboardBtn.position(nextX, footerY);
		nextX = keyboardBtn.x + keyboardBtn.width + gap;

		backspaceBtn.position(nextX, footerY);
	}
	else
	{
		toolsBtn.position(nextX, footerY);
		nextX = toolsBtn.x + toolsBtn.width + gap;

		reloadBtn.position(nextX, footerY);
		nextX = reloadBtn.x + reloadBtn.width + gap;

		sortBtn.position(nextX, footerY);
		nextX = sortBtn.x + sortBtn.width + gap;

#if defined(MUSIC)
		if (RootDisplay::mainDisplay->music) {
			muteBtn.position(nextX, footerY);
			// el icono de musica (altavoz) va DENTRO del boton, alineado a
			// su derecha, junto al icono del boton fisico (que queda a la
			// izquierda) - asi no queda "flotando" fuera del recuadro
			int iconY = muteBtn.y + (muteBtn.height - muteIcon.height) / 2;
			int iconX = muteBtn.x + muteBtn.width - muteIcon.width - 10/SCALER;
			muteIcon.position(iconX, iconY);
			unmuteIcon.position(iconX, iconY);
			nextX = muteBtn.x + muteBtn.width + gap;
		}
#endif
	}

#if defined(MUSIC)
	// "reproduciendo ahora" (o el aviso de modo applet) va despues de los
	// demas botones, sin invadir el area de Salir
	nowPlayingText.position(nextX, footerY + (quitBtn.height - nowPlayingText.height) / 2);
	nowPlayingIcon.position(nowPlayingText.x - nowPlayingIcon.width - 5/SCALER, nowPlayingText.y);
#endif
#endif
}

void AppList::clearCards()
{
	this->highlighted = -1;
	super::removeAll();
	appCards.clear();
}

void AppList::reorient()
{
	// remove a highilight if it exists (TODO: extract method, we use this everywehre)
	if (this->highlighted >= 0 && this->highlighted < (int)this->elements.size() && this->elements[this->highlighted])
		this->elements[this->highlighted]->elasticCounter = NO_HIGHLIGHT;
}

void AppList::cycleSort()
{
	// evita que una misma pulsacion cambie el orden dos veces seguidas
	static Uint32 lastCycleTicks = 0;
	Uint32 now = SDL_GetTicks();
	if (lastCycleTicks != 0 && now - lastCycleTicks < 200)
		return;
	lastCycleTicks = now;

	reorient();
	sortMode = (sortMode + 1) % TOTAL_SORTS;
	// "por descargas" ya no se ofrece: el servidor no lleva ese conteo (todos los
	// componentes tendrian 0 y el orden no significaria nada)
	if (sortMode == POPULARITY)
		sortMode = (sortMode + 1) % TOTAL_SORTS;
	update();
}

void AppList::toggleAudio()
{
#if defined(MUSIC)

	if (Mix_PausedMusic()) {
		Mix_ResumeMusic();
	} else {
		Mix_PauseMusic();
	}

	auto isMusicAllowedByDefault = ((MainDisplay*)RootDisplay::mainDisplay)->getDefaultAudioStateForPlatform();
	auto isMusicPlayingCurrently = !Mix_PausedMusic();
	bool isSoundSettingDefaultBehavior = isMusicAllowedByDefault == isMusicPlayingCurrently; // music allowed + paused == inverted
	
	if (isSoundSettingDefaultBehavior) {
		// the default sound behavior is desired, so delete the toggle file
		if (std::filesystem::exists(SOUND_PATH)) {
			std::filesystem::remove(SOUND_PATH);
		}
	} else {
		// the sound behavior is toggled, create the toggle file
		std::ofstream soundFile(SOUND_PATH);
		soundFile.flush();
	}

	// Solo se refresca lo que cambia (icono de sonido + texto "reproduciendo").
	// Antes se llamaba a update(), que reconstruye TODAS las tarjetas de
	// componentes (ordenar, crear, posicionar...) y por eso el boton tardaba
	// en responder.
	super::remove(&muteIcon);
	super::remove(&unmuteIcon);
	if (RootDisplay::mainDisplay->music)
		Mix_PausedMusic() ? super::append(&muteIcon) : super::append(&unmuteIcon);
	updateNowPlayingText();
	positionChrome();
#endif
}

// ---- Busqueda con el teclado del sistema ----

void AppList::applySearch(const std::string& query)
{
	const int si = sidebar->searchIndex();
	if (si >= 0 && sidebar->curCategory != si)
	{
		sidebar->prevCategory = sidebar->curCategory;
		sidebar->curCategory = si;
	}
	sidebar->searchQuery = query;
	sidebar->searchModeActive = true;
	this->y = 0;
	update();
}

void AppList::clearSearch()
{
	sidebar->searchModeActive = false;
	sidebar->searchQuery.clear();
	const int si = sidebar->searchIndex();
	if (sidebar->curCategory == si)
	{
		int back = sidebar->prevCategory;
		if (back < 0 || back >= TOTAL_CATS || back == si)
			back = 0;
		sidebar->curCategory = back;
	}
	this->y = 0;
	update();
}

void AppList::openSearch()
{
	std::string typed;
	if (!SystemKeyboard::ask("Buscar", "Nombre, autor o descripcion", sidebar->searchQuery, 64, typed))
		return; // cancelado (o plataforma sin teclado de sistema): no se cambia nada

	// recorta espacios de los extremos
	size_t b = typed.find_first_not_of(" \t");
	size_t e = typed.find_last_not_of(" \t");
	std::string text = (b == std::string::npos) ? std::string() : typed.substr(b, e - b + 1);

	if (text.empty())
	{
		// confirmo vacio: si habia una busqueda activa, se limpia
		if (sidebar->searchModeActive)
			clearSearch();
		return;
	}
	applySearch(text);
}

void AppList::launchSettings(bool isCredits)
{
	(void)isCredits;
	// if (isCredits) {
		RootDisplay::switchSubscreen(new AboutScreen(this->get));
	// } else {
	// 	RootDisplay::switchSubscreen(new FeedbackCenter(this));
	// }
}
