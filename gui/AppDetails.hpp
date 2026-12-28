#ifndef APPDETAILS_H_
#define APPDETAILS_H_

#include "AppDetailsContent.hpp"
#include "AppCard.hpp"
#include "DimOverlay.hpp"
#include "RangeProbe.hpp"
#include "InstallQueue.hpp"

class AppList;

class AppDetails : public Element
{
public:
	AppDetails(Package& package, AppList* appList, AppCard* appCard = NULL);
	~AppDetails();

	// updateMode: 0 = normal (tamano de descarga); 1 = actualizacion incremental calculando;
	// 2 = actualizacion con tamano conocido (updateBytes); 3 = actualizacion, tamano no disponible
	std::string getPackageDetails(Package* package, int updateMode = 0, uint64_t updateBytes = 0);
	std::string getAction(Package* package);
	bool process(InputEvents* event);
	void render(Element* parent);
	bool launchFile(char* path, char* context);
	bool themeInstall(char* installerPath);
	void getSupported();

	CST_Color red = { 0xFF, 0x00, 0x00, 0xff };
	CST_Color gray = { 0x50, 0x50, 0x50, 0xff };
	CST_Color black = { 0x00, 0x00, 0x00, 0xff };
	CST_Color white = { 0xFF, 0xFF, 0xFF, 0xff };
	CST_Color sdGood = { 0x5C, 0xE0, 0x7A, 0xff }; // espacio suficiente (verde)
	CST_Color sdBad = { 0xFF, 0x5A, 0x5A, 0xff };  // espacio insuficiente (rojo)

	bool operating = false;
	Package* package = NULL;
	Get* get = NULL;
	AppList* appList = NULL;
	AppCard* appCard = NULL;
	ProgressBar* pbar = NULL;
	int highlighted = -1;

	bool canLaunch = false;

	// the callback method to update the currently displayed pop up (and variables it needs)
	static int updateCurrentlyDisplayedPopup(void* clientp, double dlnow);
	static int updatePopupStatus(int status, int num = 1, int num_total = 1);
	static int lastFrameTime;

	// cancelacion: mantener B 5 segundos mientras se descarga/extrae/instala.
	// pollCancel revisa la tecla (y atiende los eventos pendientes); force =
	// true la ignora el limitador de frecuencia. pollCancelHook es la version
	// sin argumentos que se engancha a libget (g_libget_poll).
	static void pollCancel(bool force);
	static void pollCancelHook();

	void proceed();
	void removePackage();
	// "Elegir idioma" (componente instalado y al dia con "opciones"): instala solo el zip del idioma elegido
	void chooseLanguage();
	void back();
	void launch();

	// --- cola de instalaciones (ver InstallQueue.hpp) ---
	// Anade o quita este componente de la cola (boton Y).
	void toggleQueue();
	// Empieza a instalar lo que haya en la cola, uno tras otro (se llama desde Herramientas).
	static void startQueue(AppList* list);
	// Texto del boton segun este componente este o no en la cola.
	std::string queueLabel() const;

	void moreByAuthor();
	void leaveFeedback();

	void preInstallHook();
	void postInstallHook();

	ProgressBar downloadProgress;

	// on some platform + package combinations, we need to quit after installing
	bool quitAfterInstall = false;

private:
	// true si la operacion en curso es borrar (boton Borrar, o componente ya instalado)
	bool isUninstall() const;
	// acomoda los botones en la barra inferior
	void layoutFooter();
	bool forceUninstall = false;
	bool hasRemoveBtn = false;
	bool hasLangBtn = false;
	bool canQueue = false;        // se puede anadir a la cola (no instalado, no bloqueado)
	// pantalla abierta por la cola: instala sola, sin avisos, y pasa al siguiente
	bool queueMode = false;
	bool queueAutoStart = false;  // aun no empezo (espera unos cuadros para dibujarse antes)
	int queueFrames = 0;
	int queueOption = -1;         // idioma elegido al anadirlo
	static AppDetails* makeQueued(AppList* list); // saca el siguiente de la cola (o nullptr)
	// Termina este elemento de la cola: pasa al siguiente o muestra el resumen y vuelve a la lista.
	void queueAdvance(bool stopped);
	void queueRecord(int kind, const std::string& detail);
	bool languageOnly = false; // la operacion en curso es solo el cambio de idioma
	int pendingOption = -1;    // idioma ya elegido para la proxima operacion (-1 = preguntar)
	// muestra el menu "Elige tu idioma"; devuelve el indice de "opciones" o -1 si se cancela
	int askLanguage();

	Button* start = nullptr;
	TextElement* errorText = nullptr;
	Button download;
	Button removeBtn; // "Borrar" cuando hay una actualizacion pendiente
	Button cancel;
	Button langBtn;   // "Elegir idioma" (solo instalado + al dia + con "opciones")
	Button queueBtn;  // "Anadir a la cola" / "Quitar de la cola" (Y)
	TextElement details;
	TextElement langTag; // "Idioma a seleccionar" (verde), debajo de la licencia
	TextElement sdFree;    // titulo: espacio libre en la SD (siempre blanco)
	TextElement sdFreeVal; // cantidad (verde / rojo)
	TextElement installedTag; // "Juego instalado" (verde) cuando ya esta instalado y al dia
	TextElement sdMode;    // tipo de instalacion: "Descarga + Instalacion" / "Descarga directa" / "Instalacion Directa"
	TextElement sdNeed;    // titulo: espacio recomendado (siempre blanco)
	TextElement sdNeedVal; // cantidad (verde / rojo)
	AppDetailsContent content;
	TextElement downloadStatus;
	TextElement downloadPercent;
	TextElement cancelHint; // cuenta regresiva / "Cancelando..." (el aviso normal es hintLeft + icono + hintRight)
	TextElement downloadSpeed; // "12.4 MB/s  |  8 conexiones" (solo mientras se descarga)
	TextElement queueInfo;     // "Cola: 2 de 5" (solo cuando esta pantalla la abrio la cola)
	bool showSpeed = false;    // true cuando la fase actual es la descarga

	// aviso normal de cancelacion: "Mantén [B] 5 segundos para cancelar" (texto + icono + texto)
	TextElement hintLeft;
	TextElement hintRight;
	ImageElement hintIcon;
	int hintY = 0;
	// panel de espacio en la SD (se rehace cuando termina la consulta de rangos del servidor)
	void updateSdPanel();
	void refreshDetails(); // texto de detalles (tamano / actualizacion) + panel de espacio
	std::shared_ptr<rangeprobe::Shared> updateShared; // tamano del zip de actualizacion (si aplica)
	int updateShown = -1;                             // estado con el que se dibujo
	std::shared_ptr<rangeprobe::Shared> rangeShared; // ¿el servidor admite descarga por rangos?
	int rangeShown = -1;                             // estado con el que se dibujo el panel
	void showHintIdle();                       // muestra el aviso normal con el icono de B
	void showHintText(const std::string& text); // muestra solo un texto (cuenta regresiva)

	// pantalla de descanso (OLED): "Pulsa [+] para apagar la pantalla" al pie y, al pulsar +,
	// pantalla negra con el porcentaje y la velocidad moviendose despacio. Cualquier boton
	// o toque la despierta; al terminar la operacion vuelve sola.
	TextElement plusLeft;
	TextElement plusRight;
	TextElement plusFallback;
	ImageElement plusIcon;
	DimOverlay restDim;
	CST_Color restColor = { 0x78, 0x78, 0x78, 0xFF }; // gris tenue
	TextElement restPercent;
	TextElement restSpeed;
	std::string restPercentStr = "0%";  // texto vigente (lo actualiza el callback de progreso)
	std::string restSpeedStr = " ";
	std::string restPercentShown;       // el que ya esta dibujado (para no regenerar texturas)
	std::string restSpeedShown;
	bool restAllowed = false;           // solo en descargas/instalaciones, no al borrar
	void showPlusHint();
	void renderRestFrame();
};

#endif
