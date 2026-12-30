#include "AppList.hpp"
#include "DimOverlay.hpp"
#include "../libs/chesto/src/RootDisplay.hpp"
#include "../libs/chesto/src/TextElement.hpp"
#include "../libs/chesto/src/Button.hpp"
#include "../libs/chesto/src/ProgressBar.hpp"
#include <functional>
#include <unordered_map>
#include <vector>
#include <string>

#if defined(MUSIC)
#include <SDL2/SDL_mixer.h>
#endif

#if defined(SWITCH)
#include <switch.h>
#define PLATFORM "Switch"
#elif defined(__WIIU__)
#define PLATFORM "Wii U"
#elif defined(_3DS) || defined(_3DS_MOCK)
#define PLATFORM "3DS"
#elif defined(WII) || defined(WII_MOCK)
#define PLATFORM "Wii"
#else
#define PLATFORM "Generic"
#endif

#ifdef USE_OSC_BRANDING
#define LOGO_PATH       RAMFS "res/open-hbas-logo.png"
#define LOGO_PATH_UNICO LOGO_PATH // esta rama de branding no usa el icono alterno
#else
#define LOGO_PATH       RAMFS "res/icon.png"
// icono alterno que se usa cuando el hash de sd:atmosphere/package3 es
// valido (ver gAtmosphereValid en main.hpp / Sidebar.cpp)
#define LOGO_PATH_UNICO RAMFS "res/icon_unico.png"
#endif

class MainDisplay : public RootDisplay
{
public:
	MainDisplay();
	~MainDisplay();

	bool process(InputEvents* event);
	void render(Element* parent);

	void drawErrorScreen(std::string troubleshootingText);
	bool getDefaultAudioStateForPlatform();
	void setupMusic();
	void beginInitialLoad();

	bool checkMetaRepoForUpdates(Get* get);
	bool checkSelfUpdate();          // compara version remota vs APP_VERSION
	void updateSidebarColor();

	Get* get = NULL;

	bool error = false;
	bool atLeastOneEnabled = false;

	static int updateLoader(void* clientp, double dlnow);

	// Pantalla de mensaje "estilo descarga" (fondo oscurecido de pantalla
	// completa + texto suelto, sin caja flotante) para todo el flujo de
	// auto-actualizacion: confirmacion, progreso, y resultado final
	// (exito o error). Bloqueante: espera a que el usuario responda.
	// - withCancel = true  -> muestra [A] Aceptar / [B] Cancelar, devuelve
	//                         true solo si confirma con A.
	// - withCancel = false -> solo aviso informativo, [A]/[B] cierran y
	//                         siempre devuelve true.
	bool showFullscreenPrompt(const std::string& title, const std::string& message, bool withCancel);

	// Aviso sin botones mientras se ejecuta `work` (bloquea el hilo de la interfaz): fondo
	// oscurecido + titulo + texto. Se quita solo al terminar. No espera ninguna tecla.
	void runWithBusyMessage(const std::string& title, const std::string& message, const std::function<void()>& work);

	// Menu de eleccion: rectangulo semitransparente al centro con el titulo y una fila por opcion.
	// Arriba/abajo + A (o tocar una fila) elige; B o "Cancelar" cancela.
	// Devuelve el indice elegido (0..n-1) o -1 si se cancelo.
	int showChoicePrompt(const std::string& title, const std::vector<std::string>& choices);

	// callback de progreso real para la descarga del .nro de auto-actualizacion
	static int updateSelfUpdateProgress(void* clientp, double dlnow);
	ProgressBar* selfUpdateProgressBar = nullptr;
	TextElement* selfUpdatePercentText = nullptr;

	bool showingSplash = true;
	bool renderedSplash = false;
	ImageElement *spinner = nullptr;
	ImageElement *splashImage = nullptr; // imagen de pantalla completa durante la carga inicial
	void hideSplash();                   // quita splash + spinner (carga lista o error)

	// Recargar lista (boton +): vuelve a descargar repo.json (sin cache) y rehace la
	// lista. Si falla se conserva la lista actual y se avisa.
	void reloadList();
	bool reloading = false;
	void showLoadingOverlay();           // splash + spinner (carga inicial y recarga)

	void playSFX();

#if defined(MUSIC)
	Mix_Chunk* click_sfx;
#endif

private:
	Sidebar sidebar;
	AppList appList;
};

class ErrorScreen : public Element
{
public:
	ErrorScreen(std::string errorMessage, std::string troubleshootingText);

private:
	ImageElement icon;
	TextElement title;
	TextElement errorMessage;
	TextElement troubleshooting;
	Button btnQuit;
};

bool isEarthDay();