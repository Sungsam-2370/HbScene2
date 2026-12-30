#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <vector>
#include <cmath>
#include <algorithm>
#include <sys/statvfs.h>

#if defined(SWITCH)
#include <switch.h>
#include "../libs/get/src/nspinstall/NspAutoInstall.hpp"
#include "../libs/get/src/nspinstall/ForwarderInstall.hpp"
#include "../libs/get/src/nspinstall/es_ipc.h"
#include "../libs/get/src/nspinstall/ns_ext_ipc.h"
#endif

#if defined(__WIIU__)
#include "../libs/librpxloader/include/rpxloader/rpxloader.h"
#endif

#include "../libs/get/src/Get.hpp"
#include "../libs/get/src/Utils.hpp"
#include "../libs/get/src/Cancel.hpp"

#include "../libs/chesto/src/RootDisplay.hpp"
#include "../libs/chesto/src/Constraint.hpp"

#include "AppDetails.hpp"
#include "AppList.hpp"
#include "Sidebar.hpp"
#include "FooterStyle.hpp"
#include "MainDisplay.hpp"
#include "Feedback.hpp"
#include "ThemeManager.hpp"
#include "ProtectedCategories.hpp"
#include "RecentContentPolicy.hpp"
#include "SupporterBenefit.hpp"
#include "main.hpp"
#include "TransferSummary.hpp"
#include "../libs/get/src/ZipUtil.hpp"
// gAtmosphereValid se declara en main.hpp y se define en main.cpp

int AppDetails::lastFrameTime = 99;

// --- cancelacion con B mantenido ---
static constexpr int CANCEL_HOLD_MS = 5000;
static int gBHeldSince = 0;      // instante en que se presiono B (0 = no esta presionada)
static int gLastHintSecs = -2;   // ultimo estado mostrado en el aviso (para no redibujar de mas)
static int gLastPollTick = 0;
static bool gOpIsUninstall = false; // la operacion en curso es un borrado: no se puede cancelar con B
static bool gRestMode = false; // pantalla de descanso activa (solo durante una descarga/instalacion)

// medidor de velocidad: ultima muestra (instante y bytes) y valor suavizado
static int gSpeedLastTick = 0;
static unsigned long long gSpeedLastBytes = 0;
static double gSpeedMBs = 0.0;

// Botones de la pantalla de detalle: en Switch/PC van en la barra inferior (planos, solo
// icono + texto, igual que la lista); en 3DS se mantienen los botones de siempre.
#if defined(_3DS) || defined(_3DS_MOCK)
#define DETAILS_BTN_STYLE true, 30 / SCALER, 250
#else
#define DETAILS_BTN_STYLE false, FOOTER_BTN_TEXT_SIZE, 0, 1.8f
#endif

// Jerarquia: el boton principal (Descargar / Actualizar) lleva el texto mas grande que
// los demas botones. Solo crece el texto: el icono conserva su tamano (se compensa iconScale).
static constexpr int MAIN_BTN_EXTRA_TEXT = 10; // 16 + 10 = 26
static bool isMainDownloadAction(const Package& p)
{
	return p.getStatus() == GET || p.getStatus() == UPDATE;
}
#if defined(_3DS) || defined(_3DS_MOCK)
#define DETAILS_MAIN_BTN_SIZE(p) 30 / SCALER
#define DETAILS_MAIN_BTN_ICON(p) 1.5f
#else
#define DETAILS_MAIN_BTN_SIZE(p) (FOOTER_BTN_TEXT_SIZE + (isMainDownloadAction(p) ? MAIN_BTN_EXTRA_TEXT : 0))
#define DETAILS_MAIN_BTN_ICON(p) (1.8f * FOOTER_BTN_TEXT_SIZE / (float)(FOOTER_BTN_TEXT_SIZE + (isMainDownloadAction(p) ? MAIN_BTN_EXTRA_TEXT : 0)))
#endif

// --- espacio en la SD ---
// Una sola fuente de numeros para el panel del detalle y para el aviso previo a descargar.
// Segun como se vaya a instalar el componente:
//  - zip normal ("Descarga + Instalacion"): el zip se guarda y luego se extrae,
//    asi que hace falta filesize + extracted.
//  - descarga por rangos ("Descarga directa"): el zip NO se guarda, solo extracted.
//  - "instalacion_directa" (NSP/NSZ): tampoco se guarda el archivo, solo extracted.
// En todos los casos el recomendado = lo necesario x1.1 (10 % de margen).
//  - minimum: lo estrictamente necesario (sin margen); por debajo se bloquea
//  - recommended: minimum + 10 %
enum SdMode
{
	SD_ZIP,   // "Descarga + Instalacion"
	SD_RANGE, // "Descarga directa"
	SD_NSP,   // "Instalacion Directa"
	SD_UPDATE,        // "Actualizacion" (zip incremental que se guarda y se extrae)
	SD_UPDATE_DIRECT  // "Actualizacion directa" (zip incremental por rangos, sin guardarlo)
};

struct SdSpace
{
	uint64_t freeBytes = 0;
	uint64_t minimum = 0;
	uint64_t recommended = 0;
	bool freeKnown = false;
	bool needKnown = false;
	SdMode mode = SD_ZIP;
};

static const char* sdModeLabel(SdMode m)
{
	switch (m)
	{
	case SD_RANGE:
		return "Descarga directa";
	case SD_NSP:
		return "Instalacion Directa";
	case SD_UPDATE:
		return "Actualizacion";
	case SD_UPDATE_DIRECT:
		return "Actualizacion directa";
	default:
		return "Descarga + Instalacion";
	}
}

// rangeState: resultado de la consulta de rangos del servidor (rangeprobe::State).
// Mientras no se sepa (Unknown) se usa el calculo del zip normal, que es el mas exigente.
// updateBytes > 0: el componente se va a actualizar con el zip incremental y ese es su tamano.
//  - si el servidor admite rangos (updateExtracted > 0): el zip no se guarda, solo hace falta
//    lo extraido (recomendado = extraido x1.1)
//  - si no: el zip se guarda Y se extrae, y lo extraido no se sabe sin bajarlo; se toma el tamano
//    del zip como base y se duplica: recomendado = zip x2 x1.1
static SdSpace computeSdSpace(Get* get, const Package& package, int rangeState, uint64_t updateBytes = 0,
                              uint64_t updateExtracted = 0)
{
	SdSpace r;
	if (get)
	{
		struct statvfs sv;
		if (statvfs(get->mTmp_path.c_str(), &sv) == 0)
		{
			uint64_t unit = sv.f_frsize ? sv.f_frsize : sv.f_bsize;
			r.freeBytes = (uint64_t)sv.f_bavail * unit;
			r.freeKnown = true;
		}
	}

	// tamano extraido; si el repo no lo trae se usa el de la descarga como aproximacion
	const uint64_t extracted = package.getExtractedSize() > 0 ? package.getExtractedSize() : package.getDownloadSize();

	if (updateBytes > 0 && updateExtracted > 0)
	{
		r.mode = SD_UPDATE_DIRECT;
		r.minimum = updateExtracted;
	}
	else if (updateBytes > 0)
	{
		r.mode = SD_UPDATE;
		r.minimum = updateBytes * 2;
	}
	else if (package.isDirectOnly())
	{
		r.mode = SD_NSP;
		r.minimum = extracted;
	}
	else if (rangeState == rangeprobe::Yes)
	{
		r.mode = SD_RANGE;
		r.minimum = extracted;
	}
	else
	{
		r.mode = SD_ZIP;
		r.minimum = package.getDownloadSize() + package.getExtractedSize();
	}
	r.recommended = r.minimum + r.minimum / 10;
	r.needKnown = r.minimum > 0;
	return r;
}

void AppDetails::updateSdPanel()
{
	auto tr = [](const char* key, const char* fallback) {
		std::string t = i18n(key);
		return (t == key) ? std::string(fallback) : t;
	};

	this->rangeShown = rangeShared ? rangeShared->state.load() : (int)rangeprobe::No;
	this->updateShown = updateShared ? updateShared->state.load() : (int)rangeprobe::No;
	const uint64_t updBytes = (updateShared && updateShown == rangeprobe::Yes) ? (uint64_t)updateShared->size.load() : 0;
	// extraido del zip de actualizacion: solo si el servidor admite rangos Y el modo directo esta activo
	uint64_t updExtracted = 0;
#if HBS_RANGE_PROBE
	if (updBytes > 0 && updateShared->range.load() && libgetDirectInstallEnabled() && libget_download_connections > 1)
		updExtracted = (uint64_t)updateShared->usize.load();
#endif
	const SdSpace sd = computeSdSpace(get, *package, this->rangeShown, updBytes, updExtracted);
	const uint64_t freeBytes = sd.freeBytes;
	const uint64_t recommended = sd.recommended;
	const bool freeKnown = sd.freeKnown;
	const bool needKnown = sd.needKnown;

	// instalado y al dia: en lugar del tamano de descarga y el espacio recomendado se muestra
	// cuanto ocupa en la SD (lo que se recupera al borrarlo)
	const bool installed = (package->getStatus() == INSTALLED);

	CST_Color* status = &white; // sin datos suficientes: color normal
	if (!installed && freeKnown && needKnown)
		status = (freeBytes >= recommended) ? &sdGood : &sdBad;

	uint64_t occupied = package->getExtractedSize();
	if (occupied == 0 && package->isDirectOnly())
		occupied = package->getDownloadSize(); // NSP/NSZ: el archivo es lo que ocupa

	sdFree.setText(tr("details.sdfree", "Espacio libre en SD:"));
	sdFree.update();
	sdFreeVal.setText(freeKnown ? getHumanReadableBytes(freeBytes) : std::string("N/D"));
	sdFreeVal.setColorPtr(status);
	sdFreeVal.update();

	installedTag.setText(installed ? "Juego instalado" : " ");
	installedTag.update();

	sdMode.setText(installed ? std::string(" ") : std::string(sdModeLabel(sd.mode)));
	sdMode.update();

	if (installed)
	{
		sdNeed.setText("El juego ocupa:");
		sdNeedVal.setText(occupied > 0 ? getHumanReadableBytes(occupied) : std::string("N/D"));
	}
	else
	{
		sdNeed.setText(tr("details.sdrecommended", "Espacio recomendado:"));
		sdNeedVal.setText(needKnown ? getHumanReadableBytes(recommended) : std::string("N/D"));
	}
	sdNeed.update();
	sdNeedVal.setColorPtr(status);
	sdNeedVal.update();

	const int gap = 12 / SCALER;
	const int tight = 2 / SCALER;
	const int px = SCREEN_WIDTH - 310;
	// debajo de los detalles: etiqueta de instalado (verde), tipo de instalacion, recomendado y libre
	int y = details.y + details.height + gap;
	installedTag.position(px, y);
	if (installed)
		y = installedTag.y + installedTag.height + gap;
	sdMode.position(px, y);
	sdNeed.position(px, installed ? y : sdMode.y + sdMode.height + tight);
	sdNeedVal.position(px, sdNeed.y + sdNeed.height + tight);
	sdFree.position(px, sdNeedVal.y + sdNeedVal.height + gap);
	sdFreeVal.position(px, sdFree.y + sdFree.height + tight);
}

// Texto de los detalles hasta la linea de licencia (inclusive). Sirve para armar el texto y para
// medir donde queda la linea verde "Idioma a seleccionar" (justo debajo de la licencia).
static std::string detailsPrefix(Package* package)
{
	std::stringstream s;
	s << package->getTitle() << "\n\n"
	  << i18n("details.author") << " " << package->getAuthor() << "\n\n"
	  << package->getShortDescription() << "\n"
	  << i18n("details.version") << " " << package->getVersion() << "\n\n"
	  << i18n("details.license") << " " << package->getLicense();
	return s.str();
}

void AppDetails::refreshDetails()
{
	int mode = 0;
	uint64_t bytes = 0;
	if (package->getStatus() == INSTALLED)
		mode = 4; // instalado y sin actualizacion pendiente
	else if (updateShared)
	{
		const int st = updateShared->state.load();
		if (st == rangeprobe::Unknown)
			mode = 1;
		else if (st == rangeprobe::Yes)
		{
			mode = 2;
			bytes = (uint64_t)updateShared->size.load();
		}
		else
			mode = 3;
	}
	details.setText(getPackageDetails(package, mode, bytes).c_str());
	details.update();

	// componentes con "opciones": linea verde justo debajo de la licencia
	// (getPackageDetails deja una linea en blanco ahi para que quepa)
	if (package->hasLanguageOptions())
	{
		TextElement measure(detailsPrefix(package), 20 / SCALER, &white, false, 300);
		measure.update();
		int mw = 0, mh = 0;
		measure.getTextureSize(&mw, &mh);
		langTag.setText("Idioma a seleccionar");
		langTag.update();
		langTag.position(details.x, details.y + mh);
	}
	updateSdPanel(); // reacomoda tambien el panel de espacio (depende del alto de los detalles)
}

AppDetails::AppDetails(Package& package, AppList* appList, AppCard* appCard)
	: package(&package)
	, get(appList->get)
	, appList(appList)
	, appCard(appCard)
	, downloadProgress()
#if defined(_3DS) || defined(_3DS_MOCK)
	, download(getAction(&package), package.getStatus() == INSTALLED ? X_BUTTON : A_BUTTON, DETAILS_BTN_STYLE)
#else
	, download(getAction(&package), package.getStatus() == INSTALLED ? X_BUTTON : A_BUTTON, false, DETAILS_MAIN_BTN_SIZE(package), 0, DETAILS_MAIN_BTN_ICON(package))
#endif
	, removeBtn(i18n("details.remove"), X_BUTTON, DETAILS_BTN_STYLE)
	, cancel(i18n("details.cancel"), B_BUTTON, DETAILS_BTN_STYLE)
	, langBtn("Elegir idioma", A_BUTTON, DETAILS_BTN_STYLE)
	, queueBtn("Añadir a la cola", Y_BUTTON, DETAILS_BTN_STYLE)
	, details(getPackageDetails(&package).c_str(), 20 / SCALER, &white, false, 300)
	, langTag(" ", 20 / SCALER, &sdGood, false, 300)
	, sdFree(" ", 20 / SCALER, &white, false, 300)
	, sdFreeVal(" ", 20 / SCALER, &white, false, 300)
	, installedTag(" ", 20 / SCALER, &sdGood, false, 300)
	, sdMode(" ", 20 / SCALER, &white, false, 300)
	, sdNeed(" ", 20 / SCALER, &white, false, 300)
	, sdNeedVal(" ", 20 / SCALER, &white, false, 300)
	, content(&package, appList->useBannerIcons)
	, downloadStatus(i18n("details.status"), 30 / SCALER, &white)
	, downloadPercent("0%", 24 / SCALER, &white)
	, cancelHint(" ", 20 / SCALER, &white)
	, downloadSpeed(" ", 20 / SCALER, &white)
	, queueInfo(" ", 22 / SCALER, &white)
	, hintLeft("Mantén", 20 / SCALER, &white)
	, hintRight("5 segundos para cancelar", 20 / SCALER, &white)
	, hintIcon(Button::getControllerButtonImageForPlatform(B_BUTTON, false, false))
	, plusLeft("Pulsa", 20 / SCALER, &white)
	, plusRight("para apagar la pantalla", 20 / SCALER, &white)
	, plusFallback("Pulsa + para apagar la pantalla", 20 / SCALER, &white)
	, plusIcon(Button::getControllerButtonImageForPlatform(START_BUTTON, false, false))
	, restPercent("0%", 44 / SCALER, &restColor)
	, restSpeed(" ", 22 / SCALER, &restColor)
{
	// TODO: show current app status somewhere

	// download/update/remove button (2)

	download.action = std::bind(&AppDetails::proceed, this);
	removeBtn.action = std::bind(&AppDetails::removePackage, this);
	cancel.action = std::bind(&AppDetails::back, this);
#if defined(_3DS) || defined(_3DS_MOCK)
	download.position(SCREEN_WIDTH - 310, SCREEN_HEIGHT - 170);
	cancel.position(SCREEN_WIDTH - 310, SCREEN_HEIGHT - 90);
#endif

	// La validacion del hash de sd:atmosphere/package3 (ver checkAtmosphereHash()
	// en main.cpp) ya NO bloquea la aplicacion completa. Su alcance se redujo:
	// solo restringe la descarga de paquetes que pertenezcan a una categoria
	// "protegida" (ver ProtectedCategories.hpp, por defecto solo "PkUnico").
	// Cualquier otra categoria permite descargar sin importar el resultado
	// de la validacion.
	bool categoryRequiresValidation = isCategoryProtected(this->package->getCategory());
	bool blockedByCategoryValidation = categoryRequiresValidation && !gAtmosphereValid;

	// Restriccion independiente por antiguedad: los usuarios que NO son
	// beneficiarios (ver SupporterBenefit.hpp) deben esperar a que un
	// aporte tenga mas de kRecentContentRestrictionDays dias desde su
	// ultima actualizacion (repo.json -> "updated"). Esto aplica sin
	// importar la categoria, y es independiente de la validacion de arriba:
	// un beneficiario que descarga de una categoria protegida SIGUE
	// necesitando pasar la validacion de hash.
	bool isRecent = isPackageRecentlyUpdated(this->package->getUpdatedAtTimestamp());
	bool blockedByRecency = isRecent && !gIsSupporter;

	if (blockedByCategoryValidation && this->package->getStatus() != INSTALLED)
	{
		// Mismo estilo que el resto de avisos de la app (fondo
		// semitransparente + titulo + mensaje + boton Aceptar), en vez
		// del AlertDialog flotante que se usaba antes.
		download.action = []() {
			((MainDisplay*)RootDisplay::mainDisplay)->showFullscreenPrompt(
				"Acceso restringido",
				"Para poder descargar en esta seccion debes de usar\n"
				"el paquete de archivos del grupo Switch Scene (PkUnico)\n\n"
				"Consulta en el grupo para mas informacion\n\n"
				"Las otras secciones son libres para descargar",
				false
			);
		};
		download.updateText("Requiere PkUnico");
	}
	else if (blockedByRecency && this->package->getStatus() != INSTALLED)
	{
		std::stringstream recentMsg;
		recentMsg << "Este es un aporte reciente\n\n"
		           << "Los aportes recientes solo pueden ser\n"
		           << "descargados por miembros que apoyaron\n\n"
		           << "Deberas esperar unos dias, hasta que la \n"
		           << "fecha de subida del aporte o actualizacion\n"
		           << "sea mayor a " << kRecentContentRestrictionDays << " dias,\n\n"
		           << "Despues de la fecha se podra descarga\n"
		           << "de forma normal\n\n"
		           << "Consulta la fecha en el menu lateral\n"
		           << "derecho en cada aporte";

		// Mismo estilo que el resto de avisos de la app (fondo
		// semitransparente + titulo + mensaje + boton Aceptar), en vez
		// del AlertDialog flotante que se usaba antes.
		std::string recentMsgStr = recentMsg.str();
		download.action = [recentMsgStr]() {
			((MainDisplay*)RootDisplay::mainDisplay)->showFullscreenPrompt(
				"Aporte reciente",
				recentMsgStr,
				false
			);
		};
		download.updateText("Aporte reciente");
	}

#if !defined(_3DS) && !defined(_3DS_MOCK)
	// cola de instalaciones: solo para lo que se puede descargar ahora mismo
	// (no instalado, sin bloqueo por PkUnico / aporte reciente, y no la propia tienda)
	canQueue = !blockedByCategoryValidation && !blockedByRecency &&
	           package.getStatus() != INSTALLED &&
	           package.getPackageName() != APP_SHORTNAME;
	if (canQueue)
	{
		queueBtn.action = std::bind(&AppDetails::toggleQueue, this);
		queueBtn.updateText(queueLabel());
	}
#endif

#if defined(_3DS) || defined(_3DS_MOCK)
	download.position(SCREEN_WIDTH / SCALER - download.width / SCALER, 360);
	cancel.position(SCREEN_WIDTH / SCALER - cancel.width / SCALER, 410);
#endif

	// display an additional launch/install button if the package is installed,  and has a binary or is a theme

	bool hasBinary = package.getBinary() != "none";
	bool isTheme = package.getCategory() == "theme";

	if (package.getStatus() != GET && (hasBinary || isTheme))
	{
#if defined(_3DS) || defined(_3DS_MOCK)
		download.position(SCREEN_WIDTH - 310, SCREEN_HEIGHT - 250);
		cancel.position(SCREEN_WIDTH - 310, SCREEN_HEIGHT - 90);
#endif

		std::string buttonLabel = i18n("details.launch");
		bool injectorPresent = false;

		if (isTheme) // should only happen on switch
		{
			auto installer = get->lookup("NXthemes_Installer");
			injectorPresent = installer ? true : false; // whether or not the currently hardcoded installer package exists, in the future becomes something functionality-based like "theme_installer"
			buttonLabel = (injectorPresent && installer->getStatus() == GET) ? i18n("details.injector") : i18n("details.inject");
		}

		// show the third button if a binary is present, or a theme injector is available (installed or not)
		if (hasBinary || injectorPresent)
		{
			this->canLaunch = true;

			start = new Button(buttonLabel, START_BUTTON, DETAILS_BTN_STYLE);
#if defined(_3DS) || defined(_3DS_MOCK)
			start->position(SCREEN_WIDTH - 310, SCREEN_HEIGHT - 170);
#endif
			start->action = std::bind(&AppDetails::launch, this);
			super::append(start);
		}
	}

	// more details

	details.position(SCREEN_WIDTH - 310, 50);
	super::append(&details);
	if (package.hasLanguageOptions())
		super::append(&langTag);

	// espacio libre en la SD y espacio recomendado, debajo de los detalles
	{
		// ¿se podra instalar por rangos? (solo Switch, con el modo directo activo y un .zip
		// que no sea ya una instalacion directa). Se averigua en segundo plano; mientras tanto
		// el panel muestra el calculo del zip normal.
		std::string probeUrl;
#if HBS_RANGE_PROBE
		if (!package.isDirectOnly() && package.getStatus() != INSTALLED && libgetDirectInstallEnabled() &&
		    libget_download_connections > 1 && package.getUrlFileExt() == ".zip")
			probeUrl = package.getBaseZipUrl();
#endif
		this->rangeShared = probeUrl.empty() ? nullptr : rangeprobe::start(probeUrl);

		// actualizacion incremental aplicable: se consulta cuanto pesa su zip
		if (package.getStatus() == UPDATE && package.canUseUpdateZip())
			this->updateShared = rangeprobe::startSize(package.getUpdateUrl());

		super::append(&installedTag);
		super::append(&sdFree);
		super::append(&sdFreeVal);
		super::append(&sdMode);
		super::append(&sdNeed);
		super::append(&sdNeedVal);
		refreshDetails();
	}

	// the scrollable portion of the app details page
	super::append(&content);

	super::append(&download);
	// con una actualizacion pendiente el boton principal es "Actualizar"; tambien se
	// puede borrar el componente (antes solo aparecia Borrar si estaba al dia)
	if (package.getStatus() == UPDATE)
	{
		hasRemoveBtn = true;
		super::append(&removeBtn);
	}
	super::append(&cancel);
	if (canQueue)
		super::append(&queueBtn);
	// instalado y al dia + "opciones": boton para cambiar de idioma sin bajar todo otra vez
	if (package.hasLanguageOptions() && package.getStatus() == INSTALLED)
	{
		hasLangBtn = true;
		langBtn.action = std::bind(&AppDetails::chooseLanguage, this);
		super::append(&langBtn);
	}
	layoutFooter();

	downloadProgress.width = PANE_WIDTH;
	downloadProgress.position(SCREEN_WIDTH / 2 - downloadProgress.width / 2, PANE_WIDTH / 2 - 5);
	downloadProgress.color = 0xff0000ff;
	downloadProgress.dimBg = true;

	// download informations (not visible until the download is started)
	downloadStatus.position(SCREEN_WIDTH / 2 - downloadProgress.width / 2, PANE_WIDTH / 2 - 70 / SCALER);

	// contador de porcentaje, centrado, debajo de la barra de progreso
	downloadPercent.position(SCREEN_WIDTH / 2, PANE_WIDTH / 2 + 15 / SCALER);
	downloadPercent.constrain(ALIGN_CENTER_HORIZONTAL, 0);

	// velocidad de descarga, entre el porcentaje y el aviso de cancelacion
	downloadSpeed.position(SCREEN_WIDTH / 2, PANE_WIDTH / 2 + 56 / SCALER);
	downloadSpeed.constrain(ALIGN_CENTER_HORIZONTAL, 0);

	// aviso de cancelacion, debajo del porcentaje
	hintY = PANE_WIDTH / 2 + 94 / SCALER;
	cancelHint.position(SCREEN_WIDTH / 2, hintY);
	cancelHint.constrain(ALIGN_CENTER_HORIZONTAL, 0);
}

// Aviso normal: "Mantén [B] 5 segundos para cancelar", centrado, con el icono del boton B
void AppDetails::showHintIdle()
{
	super::remove(&cancelHint);
	super::remove(&hintLeft);
	super::remove(&hintIcon);
	super::remove(&hintRight);

	std::string iconPath = Button::getControllerButtonImageForPlatform(B_BUTTON, false, false);
	hintLeft.update();
	hintRight.update();

	if (iconPath.empty())
	{
		// sin icono disponible (mando desconocido): se escribe la letra
		cancelHint.setText("Mantén B 5 segundos para cancelar");
		cancelHint.update();
		cancelHint.position(SCREEN_WIDTH / 2, hintY);
		cancelHint.constrain(ALIGN_CENTER_HORIZONTAL, 0);
		super::append(&cancelHint);
		return;
	}

	hintIcon.loadPath(iconPath);
	const int iconSize = (int)(hintLeft.height * 1.5f);
	hintIcon.resize(iconSize, iconSize);

	const int gap = 8 / SCALER;
	const int total = hintLeft.width + gap + iconSize + gap + hintRight.width;
	int x = SCREEN_WIDTH / 2 - total / 2;

	hintLeft.position(x, hintY);
	x += hintLeft.width + gap;
	hintIcon.position(x, hintY + (hintLeft.height - iconSize) / 2);
	x += iconSize + gap;
	hintRight.position(x, hintY);

	super::append(&hintLeft);
	super::append(&hintIcon);
	super::append(&hintRight);
}

// Aviso "Pulsa [+] para apagar la pantalla", centrado al pie, con el icono del boton +
void AppDetails::showPlusHint()
{
	super::remove(&plusLeft);
	super::remove(&plusIcon);
	super::remove(&plusRight);
	super::remove(&plusFallback);

	const int y = SCREEN_HEIGHT - SIDEBAR_FOOTER_HEIGHT - 46 / SCALER;
	std::string iconPath = Button::getControllerButtonImageForPlatform(START_BUTTON, false, false);
	plusLeft.update();
	plusRight.update();

	if (iconPath.empty())
	{
		plusFallback.update();
		plusFallback.position(SCREEN_WIDTH / 2, y);
		plusFallback.constrain(ALIGN_CENTER_HORIZONTAL, 0);
		super::append(&plusFallback);
		return;
	}

	plusIcon.loadPath(iconPath);
	const int iconSize = (int)(plusLeft.height * 1.5f);
	plusIcon.resize(iconSize, iconSize);

	const int gap = 8 / SCALER;
	const int total = plusLeft.width + gap + iconSize + gap + plusRight.width;
	int x = SCREEN_WIDTH / 2 - total / 2;
	plusLeft.position(x, y);
	x += plusLeft.width + gap;
	plusIcon.position(x, y + (plusLeft.height - iconSize) / 2);
	x += iconSize + gap;
	plusRight.position(x, y);

	super::append(&plusLeft);
	super::append(&plusIcon);
	super::append(&plusRight);
}

// Cuadro de la pantalla de descanso: fondo negro opaco (en OLED = pixeles apagados) y un
// bloque pequeno de texto gris que describe una trayectoria lenta y suave (dos oscilaciones de
// periodos distintos, sin rebotes), asi nada queda fijo en ningun pixel.
void AppDetails::renderRestFrame()
{
	restDim.opacity = 0xFF;
	restDim.render(RootDisplay::mainDisplay);

	// las texturas de texto solo se regeneran cuando el texto cambia
	if (restPercentShown != restPercentStr)
	{
		restPercentShown = restPercentStr;
		restPercent.setText(restPercentStr);
		restPercent.update();
	}
	if (restSpeedShown != restSpeedStr)
	{
		restSpeedShown = restSpeedStr;
		restSpeed.setText(restSpeedStr.empty() ? " " : restSpeedStr);
		restSpeed.update();
	}

	const int w = std::max(restPercent.width, restSpeed.width);
	const int gap = 6 / SCALER;
	const int h = restPercent.height + gap + restSpeed.height;
	const double t = CST_GetTicks() / 1000.0;
	const double ax = std::max(0, (SCREEN_WIDTH - w) / 2 - 24);
	const double ay = std::max(0, (SCREEN_HEIGHT - h) / 2 - 24);
	int x = (SCREEN_WIDTH - w) / 2 + (int)(ax * sin(6.283185307179586 * t / 310.0));
	int y = (SCREEN_HEIGHT - h) / 2 + (int)(ay * sin(6.283185307179586 * t / 190.0 + 1.3));
	x &= ~1; // pasos de 2 px: no redibuja por cada pixel
	y &= ~1;

	restPercent.position(x + (w - restPercent.width) / 2, y);
	restSpeed.position(x + (w - restSpeed.width) / 2, y + restPercent.height + gap);
	restPercent.render(RootDisplay::mainDisplay);
	restSpeed.render(RootDisplay::mainDisplay);
}

// Solo texto (cuenta regresiva / "Cancelando..."): reemplaza al aviso normal
void AppDetails::showHintText(const std::string& text)
{
	super::remove(&hintLeft);
	super::remove(&hintIcon);
	super::remove(&hintRight);
	super::remove(&cancelHint);

	cancelHint.setText(text);
	cancelHint.update();
	cancelHint.position(SCREEN_WIDTH / 2, hintY);
	cancelHint.constrain(ALIGN_CENTER_HORIZONTAL, 0);
	super::append(&cancelHint);
}

AppDetails::~AppDetails()
{
	if (start)
	{
		super::remove(start);
		delete start;
	}
	if (errorText)
	{
		super::remove(errorText);
		delete errorText;
	}
}

std::string AppDetails::getPackageDetails(Package* package, int updateMode, uint64_t updateBytes)
{
	// con "actualizacion" aplicable, en lugar del tamano de descarga se muestra el de ese zip
	std::string sizeLine;
	if (updateMode == 4)
		sizeLine = ""; // instalado y al dia: no se muestra el tamano de descarga (ver installedTag)
	else if (updateMode == 0)
		sizeLine = i18n("details.size") + " " + package->getHumanDownloadSize();
	else if (updateMode == 2)
		sizeLine = "Actualizacion: ~" + getHumanReadableBytes(updateBytes);
	else if (updateMode == 1)
		sizeLine = "Actualizacion: calculando...";
	else
		sizeLine = "Actualizacion: N/D";

	// lots of details that we know about the package
	std::stringstream more_details;
	more_details << detailsPrefix(package)
				 << (package->hasLanguageOptions() ? "\n\n\n" : "\n\n") // con "opciones": una linea mas para "Idioma a seleccionar"
				 // << i18n("details.downloads") << " " << i18n_number(package->getDownloadCount()) << "\n"
				 << i18n("details.updated") << " " << i18n_date(package->getUpdatedAtTimestamp())<< "\n\n"	 
				 << sizeLine << "\n\n";
	std::string out = more_details.str();
	if (updateMode == 4)
		while (!out.empty() && out.back() == '\n')
			out.pop_back(); // sin lineas en blanco al final
	return out;
}

std::string AppDetails::getAction(Package* package)
{
	switch (package->getStatus())
	{
	case GET:
		return i18n("details.download");
	case UPDATE:
		return i18n("details.update");
	case INSTALLED:
		return i18n("details.remove");
	case LOCAL:
		return i18n("details.reinstall");
	default:
		break;
	}
	return "?";
}

void AppDetails::proceed()
{
	if (this->operating) return;

	// pantalla abierta por la cola: el idioma ya se eligio al anadirlo
	if (this->queueMode)
	{
		this->queueAutoStart = false;
		this->pendingOption = this->queueOption;
	}

	// Borrar: pide confirmacion (cubre el boton de borrar y la X del boton principal)
	if (isUninstall())
	{
		bool confirmed = ((MainDisplay*)RootDisplay::mainDisplay)->showFullscreenPrompt(
			"Borrar componente",
			"¿Deseas borrar \"" + this->package->getTitle() + "\"?",
			true);
		if (!confirmed)
			return;
	}

	// Si el paquete trae la linea "aviso" en repo.json, se muestra antes de
	// descargar: A / touch en "Aceptar" confirma, B / touch en "Cancelar" cancela.
	// (al desinstalar no hace falta)
	if (!isUninstall() && !languageOnly && !this->queueMode && !this->package->getNotice().empty())
	{
		bool confirmed = ((MainDisplay*)RootDisplay::mainDisplay)->showFullscreenPrompt(
			"Aviso", this->package->getNotice(), true);
		if (!confirmed)
			return;
	}

	// Componente con "opciones" (idiomas): al descargar o actualizar se pregunta cual instalar.
	// (con "Elegir idioma" el idioma ya viene elegido en pendingOption). B cancela todo.
	int chosenOption = pendingOption;
	pendingOption = -1;
	if (!isUninstall() && !this->queueMode && chosenOption < 0 && this->package->hasLanguageOptions())
	{
		chosenOption = askLanguage();
		if (chosenOption < 0)
			return;
	}

	// Espacio en la SD antes de empezar (no aplica al desinstalar ni a una actualizacion
	// incremental, cuyo tamano real no se conoce): si no alcanza ni para lo minimo se
	// bloquea; si alcanza pero queda justo (menos del recomendado) se pide confirmacion.
	if (!isUninstall() && !languageOnly && !(package->getStatus() == UPDATE && package->canUseUpdateZip()))
	{
		const SdSpace sd = computeSdSpace(get, *package, rangeShared ? rangeShared->state.load() : (int)rangeprobe::No);
		if (sd.freeKnown && sd.needKnown)
		{
			auto mb = [](uint64_t b) { return std::to_string((b + 1048575) / 1048576) + " MB"; };
			if (sd.freeBytes < sd.minimum && this->queueMode)
			{
				// en la cola no se frena todo por uno: se anota y se sigue con el siguiente
				queueRecord(2, "Sin espacio suficiente en la SD");
				queueAdvance(false);
				return;
			}
			if (sd.freeBytes < sd.minimum)
			{
				((MainDisplay*)RootDisplay::mainDisplay)->showFullscreenPrompt(
					"Espacio insuficiente",
					"No hay espacio suficiente en la SD\n\n"
					"Necesario: " + mb(sd.minimum) + "\n"
					"Libre: " + mb(sd.freeBytes) + "\n\n"
					"Libera espacio e intentalo de nuevo",
					false);
				return;
			}
			if (sd.freeBytes < sd.recommended)
			{
				bool go = ((MainDisplay*)RootDisplay::mainDisplay)->showFullscreenPrompt(
					"Poco espacio en la SD",
					"El espacio libre es menor al recomendado\n\n"
					"Recomendado: " + mb(sd.recommended) + "\n"
					"Libre: " + mb(sd.freeBytes) + "\n\n"
					"Puede alcanzar, pero queda muy justo.\n"
					"Quieres continuar?",
					true);
				if (!go)
				{
					if (this->queueMode)
					{
						queueRecord(2, "Omitido (poco espacio en la SD)");
						queueAdvance(false);
					}
					return;
				}
			}
		}
	}

	this->operating = true;
	gOpIsUninstall = isUninstall();
	// event->update();

	// estado de cancelacion limpio para esta operacion
	libget_cancel_reset();
	g_libget_created.clear();
	gBHeldSince = 0;
	gLastHintSecs = -2;
	gLastPollTick = 0;
	gSpeedLastTick = 0;
	gSpeedMBs = 0.0;
	showSpeed = false;
	downloadSpeed.setText(" ");
	downloadSpeed.update();

	// description of what we're doing
	super::append(&downloadProgress);
	super::append(&downloadStatus);
	super::append(&downloadPercent);
	if (this->queueMode)
	{
		auto& q = HBAS::InstallQueue::st();
		queueInfo.setText("Cola: " + std::to_string(q.total - (int)q.items.size()) + " de " + std::to_string(q.total) +
		                  "  -  " + HBAS::InstallQueue::shortTitle(*this->package, 40));
		queueInfo.update();
		queueInfo.position(SCREEN_WIDTH / 2 - downloadProgress.width / 2, PANE_WIDTH / 2 - 115 / SCALER);
		super::append(&queueInfo);
	}
	gRestMode = false;
	restAllowed = false;
	restPercentStr = "0%";
	restSpeedStr = " ";
	if (!isUninstall()) // al desinstalar no aplica
	{
		super::append(&downloadSpeed);
		showHintIdle();
		restAllowed = true;
		showPlusHint();
		g_libget_poll = &AppDetails::pollCancelHook;
	}

	// setup progress bar callback
	networking_callback = AppDetails::updateCurrentlyDisplayedPopup;
	libget_status_callback = AppDetails::updatePopupStatus;

	// if we're installing ourselves, we need to quit after on switch
	preInstallHook();

	bool wasUninstall = isUninstall();
	bool succeeded = true;
	std::string langNote; // resultado de la instalacion del idioma ("opciones"), se agrega al mensaje final

	// copia del registro actual del paquete (manifest.install + info.json), para
	// poder dejarlo EXACTAMENTE igual si el usuario cancela a mitad de camino
	const std::string pkgDir = get->mPkg_path + this->package->getPackageName() + "/";
	std::string bakManifest, bakInfo;
	bool hadManifest = false, hadInfo = false;
	if (!wasUninstall)
	{
		auto slurp = [](const std::string& path, std::string& out) -> bool {
			std::ifstream f(path, std::ios::binary);
			if (!f) return false;
			std::stringstream ss;
			ss << f.rdbuf();
			out = ss.str();
			return true;
		};
		hadManifest = slurp(pkgDir + "manifest.install", bakManifest);
		hadInfo = slurp(pkgDir + "info.json", bakInfo);
	}

	g_xfer.reset(); // estadisticas de esta operacion (resumen final)

	// install or remove this package based on the package status
	if (wasUninstall) {
		succeeded = (get->remove(*package) != 0);
	} else {
		// Paso 1 (descarga) + Paso 2 (extraccion): Get::install() hace
		// ambos, incluyendo multi-zip si el paquete lo requiere. Cada uno
		// ya tiene su propia barra de progreso (via networking_callback +
		// libget_status_callback, arriba).
		// con actualizacion incremental aplicable se usa SOLO el zip de actualizacion
		// (aunque el componente sea de instalacion directa): ni zip_url ni directa
		const bool useDeltaUpdate = package->getStatus() == UPDATE && package->canUseUpdateZip();
		const bool directOnly = package->isDirectOnly() && !useDeltaUpdate;
		if (languageOnly || directOnly)
		{
			// (languageOnly: solo se instala el zip del idioma, mas abajo)
			// instalacion directa sin zips: no hay nada que descargar/extraer
			// a la SD, el NSP/NSZ se instala mientras se baja (mas abajo)
			package->runtime_used_delta = false;
			succeeded = true;
		}
		else
		{
			succeeded = (get->install(*package) != 0);
		}

#if defined(SWITCH)
		// si la descarga o la extraccion fallaron a medias, el archivo de
		// "instalacion" (si llego a extraerse) tampoco se necesita: se borra solo ese archivo
		if (!succeeded)
			for (const auto& f : package->getInstallList())
				nspinstall::DeleteInstallFile(ROOT_PATH, f);
#endif

		// save the icon to the SD card, for offline use
		if (appCard != NULL && !directOnly && !languageOnly && !libget_cancelled()) {
			// IMPORTANTE: el caché LOCAL del icono se guarda como PNG
			// (saveTo, ya probado/confiable) aunque el servidor lo tenga
			// en JPG y la descarga/visualizacion en red siga usando JPG.
			// saveToJpg()/IMG_SaveJPG parece tener un problema real en
			// esta plataforma (crash reproducible con una sola instalacion,
			// ver historial) -- como el cache local es solo un detalle
			// interno (fallback offline), no hace falta que coincida con
			// el formato remoto.
			auto iconSavePath = std::string(get->mPkg_path) + "/" + package->getPackageName() + "/icon.png";
			appCard->icon.saveTo(iconSavePath, 256); // 256: nunca se muestra mas grande que eso, ver AppCard
			//TODO: load from a cache instead!!
		}

#if defined(SWITCH)
		// --- Paso 3: instalacion del NSP/NSZ/XCI (repo.json: "instalacion") ---
		// Paso explicito y SEPARADO de la descarga/extraccion de arriba.
		// Solo corre si el paso 1+2 salio bien y el paquete realmente
		// trae la clave "instalacion" en su repo.json.
		// "instalacion" puede ser un archivo o una lista: se instalan en orden
		std::vector<std::string> nspList;
		if (succeeded && !languageOnly)
			nspList = package->getInstallList();
		if (!nspList.empty() && package->runtime_used_delta)
		{
			// actualizacion incremental: el zip solo trae lo que cambio. Los
			// archivos de "instalacion" que no esten en la SD se omiten (no es un
			// error); si no queda ninguno, no hay nada nuevo que instalar.
			std::vector<std::string> present;
			for (const auto& f : nspList)
			{
				std::string rel = f;
				while (!rel.empty() && rel.front() == '/')
					rel.erase(0, 1);
				struct stat nspStat = {};
				if (stat((std::string(ROOT_PATH) + rel).c_str(), &nspStat) == 0)
					present.push_back(f);
				else
					printf("--> Actualizacion incremental sin archivo de instalacion [%s], se omite\n", f.c_str());
			}
			nspList = present;
		}
		bool nspStepNeeded = !nspList.empty();
			auto nspProgress = [](std::uint64_t done, std::uint64_t total, const std::string &, bool preparing) {
					// reutiliza el mismo callback de progreso/heartbeat que
					// ya usa la descarga -- todavia esta activo aca porque
					// postInstallHook() (que lo limpia) corre despues
					//
					// "preparing" = true durante CreatePlaceholder (NCM
					// reservando de antemano el espacio del archivo). Esa
					// reserva es una sola llamada bloqueante sin progreso
					// real posible -- para un NCA grande puede tardar
					// bastante, y sin este texto la barra se queda en 0%
					// sin ninguna senal de que sigue viva. Una vez que
					// arranca la escritura real (preparing == false),
					// volvemos al texto normal y el % ya avanza solo.
					auto* popup = (AppDetails*)RootDisplay::subscreen;
					if (popup != NULL)
					{
						static bool wasPreparing = false;
						if (preparing && !wasPreparing)
						{
							popup->downloadStatus.setText("Reservando espacio...");
							popup->downloadStatus.update();
						}
						else if (!preparing && wasPreparing)
						{
							popup->downloadStatus.setText("Instalando...");
							popup->downloadStatus.update();
						}
						wasPreparing = preparing;
					}

					if (networking_callback != nullptr && total > 0)
						networking_callback(nullptr, (double)done / (double)total);
				};

		if (nspStepNeeded)
		{
			// pantalla propia: reusamos los mismos elementos de
			// descarga/extraccion (misma barra, mismo estilo), solo
			// cambiando el texto para que se note que es un paso distinto
			downloadStatus.setText("Instalando...");
			downloadStatus.update();
			downloadPercent.setText("0%");
			downloadPercent.update();
			downloadPercent.constrain(ALIGN_CENTER_HORIZONTAL, 0);
			downloadProgress.percent = 0;
			RootDisplay::mainDisplay->render(NULL);

			// Los servicios de instalacion de titulos (spl/ncm/es/ns) se
			// abren SOLO aca, justo antes de usarlos, y se cierran apenas
			// terminamos -- no se mantienen abiertos toda la sesion.
			splInitialize();
			splCryptoInitialize();
			ncmInitialize();
			esInitialize();
			nsInitialize();
			nsextInitialize();

			nspinstall::AutoInstallResult nspResult;
			nspResult.success = true;
			size_t nspDone = 0;
			for (size_t i = 0; i < nspList.size(); i++)
			{
				if (nspList.size() > 1)
				{
					char txt[48];
					snprintf(txt, sizeof(txt), "Instalando %d/%d...", (int)i + 1, (int)nspList.size());
					downloadStatus.setText(txt);
					downloadStatus.update();
					downloadPercent.setText("0%");
					downloadPercent.update();
					downloadPercent.constrain(ALIGN_CENTER_HORIZONTAL, 0);
					downloadProgress.percent = 0;
					RootDisplay::mainDisplay->render(NULL);
				}

				nspResult = nspinstall::InstallNspIfRequested(
					ROOT_PATH, nspList[i], false, nspProgress);

				// Ya intentamos instalar (bien o mal): el .nsp/.nsz/.xci extraido
				// ya no se necesita en la SD, asi que se borra SOLO ese archivo.
				nspinstall::DeleteInstallFile(ROOT_PATH, nspList[i]);
				printf("--> Instalacion de NSP [%s]: %s\n",
				       nspList[i].c_str(), nspResult.success ? "OK" : "FALLO");

				if (!nspResult.success)
				{
					// se detiene en el primer fallo; los archivos restantes no se necesitan
					for (size_t j = i + 1; j < nspList.size(); j++)
						nspinstall::DeleteInstallFile(ROOT_PATH, nspList[j]);
					break;
				}
				nspDone++;
			}
			if (nspResult.success && nspList.size() > 1)
				nspResult.message = "INSTALACION EXITOSA (" + std::to_string(nspDone) + " archivos)";

			nsextExit();
			nsExit();
			esExit();
			ncmExit();
			splCryptoExit();
			splExit();

			package->runtime_install_status = nspResult.message;

			if (!nspResult.success)
				succeeded = false;
		}

		// --- Paso 3a: forwarder generado por el programa (repo.json: "forwarder") ---
		// Si el componente trae "forwarder", el forwarder se crea aca mismo con los datos del
		// repo.json (title, author, version, binary) y la imagen forwarder.jpg de su carpeta;
		// "instalacion" no se usa. Sin "forwarder" este paso no hace nada y no da error.
		// Un fallo aqui NO invalida la instalacion del componente: solo se avisa.
		if (succeeded && !languageOnly && package->hasForwarder() && !libget_cancelled())
		{
			downloadStatus.setText("Creando forwarder...");
			downloadStatus.update();
			downloadPercent.setText("0%");
			downloadPercent.update();
			downloadPercent.constrain(ALIGN_CENTER_HORIZONTAL, 0);
			downloadProgress.percent = 0;
			RootDisplay::mainDisplay->render(NULL);

			fwdinstall::Spec fw;
			fw.name = package->getTitle();
			fw.author = package->getAuthor();
			fw.version = package->getVersion();
			fw.binary = package->getBinary();
			fw.manualTitleId = package->getForwarderTitleId();
			fw.bits = package->getForwarderBits();
			fw.cores = package->getForwarderCores();

			// forwarder.jpg vive en la misma carpeta que icon.jpg en el repositorio
			{
				std::string iconUrl = package->getIconUrl();
				size_t slash = iconUrl.find_last_of('/');
				if (slash != std::string::npos)
				{
					std::string buf;
					if (downloadFileToMemoryNoCache(iconUrl.substr(0, slash + 1) + "forwarder.jpg", &buf) && !buf.empty())
						fw.iconJpeg.assign(buf.begin(), buf.end());
				}
			}

			splInitialize();
			splCryptoInitialize();
			ncmInitialize();
			nsInitialize();
			nsextInitialize();

			// id del forwarder instalado antes (actualizacion): si cambio, se borra el viejo
			std::uint64_t oldId = 0;
			if (FILE* f = fopen((pkgDir + "forwarder.id").c_str(), "rb"))
			{
				char b[40] = {};
				size_t n = fread(b, 1, sizeof(b) - 1, f);
				fclose(f);
				if (n > 0)
					oldId = strtoull(b, nullptr, 16);
			}

			fwdinstall::Result fr = fwdinstall::install(fw);

			if (fr.ok)
			{
				if (oldId != 0 && oldId != fr.titleId)
					fwdinstall::remove(oldId);
				if (FILE* f = fopen((pkgDir + "forwarder.id").c_str(), "wb"))
				{
					fprintf(f, "%016llX\n", (unsigned long long)fr.titleId);
					fclose(f);
				}
			}

			nsextExit();
			nsExit();
			ncmExit();
			splCryptoExit();
			splExit();

			std::string fwNote;
			if (fr.ok)
			{
				printf("--> Forwarder %016llX instalado\n", (unsigned long long)fr.titleId);
				if (!fr.warning.empty())
					fwNote = "AVISO: " + fr.warning;
			}
			else
				fwNote = "AVISO: no se pudo crear el forwarder: " + fr.error;
			if (!fwNote.empty())
			{
				printf("--> %s\n", fwNote.c_str());
				if (!package->runtime_install_status.empty())
					package->runtime_install_status += "\n";
				package->runtime_install_status += fwNote;
			}
		}

		// --- Paso 3b: instalacion directa (repo.json: "instalacion_directa") ---
		// El .nsp/.nsz se lee de internet con HTTP Range y se instala mientras
		// se descarga; nunca se escribe en la SD (sin limite de 4 GB de FAT32).
		if (succeeded && !languageOnly && !package->getDirectInstallUrl().empty() && !(useDeltaUpdate && package->runtime_used_delta))
		{
			downloadStatus.setText("Instalando (directo)...");
			downloadStatus.update();
			downloadPercent.setText("0%");
			downloadPercent.update();
			downloadPercent.constrain(ALIGN_CENTER_HORIZONTAL, 0);
			downloadProgress.percent = 0;
			RootDisplay::mainDisplay->render(NULL);

			splInitialize();
			splCryptoInitialize();
			ncmInitialize();
			esInitialize();
			nsInitialize();
			nsextInitialize();

			auto directResult = nspinstall::InstallNspFromUrl(
				package->getDirectInstallUrl(), false, nspProgress);

			nsextExit();
			nsExit();
			esExit();
			ncmExit();
			splCryptoExit();
			splExit();

			package->runtime_install_status = directResult.message;
			printf("--> Instalacion directa [%s]: %s\n",
			       package->getDirectInstallUrl().c_str(), directResult.success ? "OK" : "FALLO");

			if (!directResult.success)
			{
				succeeded = false;
			}
			else if (package->isDirectOnly())
			{
				// recien ahora el paquete "existe": manifest + info.json (version)
				// y el icono para uso offline. Si fallo antes, no se creo nada.
				if (!package->writeDirectInstallRecord(get->mPkg_path))
				{
					printf("--> No se pudo escribir el registro del paquete\n");
					package->runtime_install_status += "\n\n(Aviso: no se pudo guardar el registro; el juego quedo instalado pero la tienda no lo marcara como instalado.)";
				}
				else if (appCard != NULL)
				{
					auto iconSavePath = std::string(get->mPkg_path) + "/" + package->getPackageName() + "/icon.png";
					appCard->icon.saveTo(iconSavePath, 256);
				}
			}
		}
#else
		if (directOnly)
		{
			package->runtime_install_status = "La instalacion directa solo esta disponible en Switch.";
			succeeded = false;
		}
#endif

		// --- Paso 3c: idioma elegido (repo.json: "opciones") ---
		// Va al final: primero el zip normal, luego la actualizacion (si hay) y solo si lo instalado
		// ya es la ultima version del repositorio (info.json == repo) se instala el zip del idioma.
		if (succeeded && chosenOption >= 0 && !libget_cancelled())
		{
			const auto opt = package->getOptions()[(size_t)chosenOption]; // (texto, url)
			package->updateStatus(get->mPkg_path);                         // lee el info.json recien instalado
			if (package->getStatus() == INSTALLED)
			{
				downloadStatus.setText("Instalando idioma...");
				downloadStatus.update();
				downloadPercent.setText("0%");
				downloadPercent.update();
				downloadPercent.constrain(ALIGN_CENTER_HORIZONTAL, 0);
				downloadProgress.percent = 0;
				RootDisplay::mainDisplay->render(NULL);

				// Get::install apaga el callback de progreso al terminar: se vuelve a conectar
				networking_callback = AppDetails::updateCurrentlyDisplayedPopup;

				const bool okLang = get->installOption(*package, opt.second) != 0;
				if (okLang)
					langNote = "Idioma instalado: " + opt.first;
				else if (libget_cancelled())
					langNote = "Se cancelo la instalacion del idioma (" + opt.first + ").";
				else
					langNote = "No se pudo instalar el idioma (" + opt.first + ").";

				// con "Elegir idioma" el idioma ES la operacion; con una instalacion/actualizacion el
				// componente ya quedo bien y solo se avisa del idioma
				if (languageOnly)
					succeeded = okLang;
			}
			else
			{
				langNote = "El idioma NO se instalo: el componente no quedo en la ultima version del repositorio.";
				if (languageOnly)
					succeeded = false;
			}
		}
	}

	// --- Cancelado por el usuario (B 5 s) ---
	// se deshace lo que esta operacion creo y se deja el registro como estaba:
	// ni info.json ni manifest.install quedan modificados
	// (si la operacion ya habia terminado bien, una cancelacion tardia se ignora)
	const bool userCancelled = libget_cancelled() && !wasUninstall && !succeeded;
	if (userCancelled)
	{
		printf("--> Cancelado por el usuario: deshaciendo lo creado\n");
		g_libget_created.rollback(); // archivos/carpetas NUEVOS de esta operacion

		auto restore = [](const std::string& path, bool had, const std::string& content) {
			if (had)
			{
				std::ofstream f(path, std::ios::binary | std::ios::trunc);
				f << content;
			}
			else
				std::remove(path.c_str());
		};
		restore(pkgDir + "manifest.install", hadManifest, bakManifest);
		restore(pkgDir + "info.json", hadInfo, bakInfo);
		std::remove((pkgDir + "manifest.install.new").c_str());
		std::remove((pkgDir + "info.json.new").c_str());

		if (!hadManifest)
		{
			// era una instalacion nueva: tampoco debe quedar el icono ni la carpeta
			std::remove((pkgDir + "icon.png").c_str());
			std::remove((pkgDir + "icon.jpg").c_str());
			rmdir(pkgDir.c_str());
		}

		package->removeTempDownloads(get->mTmp_path);
		succeeded = false;
	}

	postInstallHook();
	g_libget_poll = nullptr;
	gBHeldSince = 0;
	libget_cancel_reset();

	// Sacar de pantalla la barra de progreso (descarga/extraccion/instalacion)
	// ANTES de mostrar el mensaje final -- si no, queda dibujada de fondo
	// con su ultimo valor ("Instalando... 0%") superpuesta con el mensaje,
	// dando la falsa impresion de que se quedo pegada.
	super::remove(&downloadProgress);
	super::remove(&downloadStatus);
	super::remove(&downloadPercent);
	super::remove(&downloadSpeed);
	super::remove(&queueInfo);
	super::remove(&cancelHint);
	super::remove(&hintLeft);
	super::remove(&hintIcon);
	super::remove(&hintRight);
	super::remove(&plusLeft);
	super::remove(&plusIcon);
	super::remove(&plusRight);
	super::remove(&plusFallback);
	gRestMode = false; // la pantalla vuelve sola al terminar
	restAllowed = false;

	// --- Paso 4: mensaje final ---
	// Solo para instalaciones (no al desinstalar), mismo estilo que el
	// dialogo de auto-actualizacion: fondo oscurecido + texto suelto,
	// titulo grande, [A]/[B] para continuar.
	if (!wasUninstall)
	{
		std::string title = succeeded ? "Instalacion exitosa" : "Hubo un problema";
		std::string message;

		if (userCancelled)
		{
			title = "Operacion cancelada";
			message = "Se cancelo la operacion.\n\nSe borro lo descargado y no se modifico "
			          "el registro (info.json / manifest) de este componente.";
			if (hadManifest)
				message += "\n\nSi ya se habian reemplazado algunos archivos, esos no se pueden "
				           "restaurar: vuelve a actualizar para completarlo.";
		}
		else if (succeeded)
		{
			if (languageOnly)
			{
				message = "Descarga e instalacion del idioma completadas con exito.";
			}
			else if (package->isDirectOnly())
			{
				message = "Descarga e instalacion completadas con exito.";
			}
			else if (package->runtime_used_direct)
			{
				message = "Instalacion directa completada con exito.";
			}
			else
			{
				message = "Descarga, extraccion";
				if (!package->getInstallList().empty() || !package->getDirectInstallUrl().empty())
					message += " e instalacion";
				message += " completadas con exito.";
			}

			{
				// resumen de velocidades (se apaga con kShowTransferSummary en TransferSummary.hpp)
				const std::string summary = TransferSummary::build();
				if (!summary.empty())
					message += "\n\n" + summary;
			}

			if (!package->runtime_install_status.empty())
				message += "\n\n" + package->runtime_install_status;

			if (!langNote.empty())
				message += "\n\n" + langNote;

			if (!package->getInstallMessage().empty())
				message += "\n\n" + package->getInstallMessage();
		}
		else
		{
			message = "No se pudo completar la instalacion de este paquete.";
			if (!package->runtime_install_status.empty())
				message += "\n\n" + package->runtime_install_status;
			if (!langNote.empty())
				message += "\n\n" + langNote;
		}

		if (!this->queueMode)
			((MainDisplay*)RootDisplay::mainDisplay)->showFullscreenPrompt(title, message, false);
		else if (userCancelled)
			queueRecord(2, "Cancelado");
		else if (succeeded)
			queueRecord(0, "");
		else
			queueRecord(1, package->runtime_install_status.empty() ? "No se pudo completar la instalacion" : package->runtime_install_status);
	}

	if (this->queueMode)
	{
		// sin aviso por componente: se pasa al siguiente (o al resumen final)
		this->package->updateStatus(get->mPkg_path);
		this->forceUninstall = false;
		this->operating = false;
		queueAdvance(userCancelled);
		return;
	}

	// refresh the screen
    RootDisplay::switchSubscreen(nullptr);

    // forzar re-evaluacion del status tras borrar
    this->package->updateStatus(get->mPkg_path);

    this->forceUninstall = false;
    this->operating = false;
    this->appList->update();
}

// Menu "Elige tu idioma" con los textos de "opciones". Devuelve el indice elegido o -1 si se cancela.
int AppDetails::askLanguage()
{
	std::vector<std::string> labels;
	for (const auto& o : package->getOptions())
		labels.push_back(o.first);
	return ((MainDisplay*)RootDisplay::mainDisplay)->showChoicePrompt("Elige tu idioma", labels);
}

// Boton "Elegir idioma": componente instalado y al dia. Solo se baja e instala el zip del idioma
// (no se descarga el zip base ni la actualizacion).
void AppDetails::chooseLanguage()
{
	if (this->operating) return;
	if (!package->hasLanguageOptions() || package->getStatus() != INSTALLED) return;

	const int idx = askLanguage();
	if (idx < 0)
		return;

	this->pendingOption = idx;
	this->languageOnly = true;
	this->proceed();
	this->languageOnly = false;
	this->pendingOption = -1;
}

// Borrar: quita el componente aunque tenga una actualizacion pendiente
// (mismo proceso que el boton de borrar de un componente al dia)
void AppDetails::removePackage()
{
	if (this->operating) return;
	this->forceUninstall = true;
	this->proceed();
	this->forceUninstall = false;
}

bool AppDetails::isUninstall() const
{
	return !languageOnly && (forceUninstall || package->getStatus() == INSTALLED);
}

// Barra inferior: mismos colores/alto que la de la lista; los botones van planos
// (solo icono + texto con el color del texto del tema). Abrir/Descargar/Borrar a
// la derecha y Cancelar (volver) fijo en el extremo izquierdo.
void AppDetails::layoutFooter()
{
#if !defined(_3DS) && !defined(_3DS_MOCK)
	const bool light = FooterStyle::iconsLight();
	CST_Color* textColor = &HBAS::ThemeManager::textPrimary;

	download.setFlat(true, light, textColor);
	removeBtn.setFlat(true, light, textColor);
	cancel.setFlat(true, light, textColor);
	if (start)
		start->setFlat(true, light, textColor);
	if (hasLangBtn)
		langBtn.setFlat(true, light, textColor);
	if (canQueue)
		queueBtn.setFlat(true, light, textColor);

	const int footerY = SCREEN_HEIGHT - (SIDEBAR_FOOTER_HEIGHT - SIDEBAR_FOOTER_LINE) / 2 - cancel.height / 2;
	const int gap = 24 / SCALER;

	// Cancelar (volver) a la izquierda
	cancel.position(20 / SCALER, footerY);

	// el resto va pegado a la derecha, de izquierda a derecha:
	//   Borrar, Abrir, Descargar/Actualizar (este ultimo en el extremo derecho)
	// si el componente ya esta instalado, el boton principal (download) ES Borrar
	// y por eso queda primero: Borrar, Abrir
	std::vector<Button*> right;
	if (package->getStatus() == INSTALLED)
	{
		right.push_back(&download);
		if (start)
			right.push_back(start);
		if (hasLangBtn)
			right.push_back(&langBtn); // en el extremo derecho
	}
	else
	{
		if (canQueue)
			right.push_back(&queueBtn); // el mas a la izquierda del grupo
		if (hasRemoveBtn)
			right.push_back(&removeBtn);
		if (start)
			right.push_back(start);
		right.push_back(&download);
	}

	int nextX = SCREEN_WIDTH - 20 / SCALER;
	for (int i = (int)right.size() - 1; i >= 0; i--)
	{
		nextX -= right[i]->width;
		// centrados verticalmente en la barra (el boton principal es mas alto)
		right[i]->position(nextX, footerY + (cancel.height - right[i]->height) / 2);
		nextX -= gap;
	}
#endif
}

void AppDetails::launch()
{
	if (!this->canLaunch) return;

	char path[8 + strlen(package->getBinary().c_str())];

	snprintf(path, sizeof(path), ROOT_PATH "%s", package->getBinary().c_str()+1);
	printf("Launch path: %s\n", path);

	FILE* file;
	bool successLaunch = false;

	if (package->getCategory() == "theme")
	{
		auto installer = get->lookup("NXthemes_Installer"); // This should probably be more dynamic in future, e.g. std::vector<Package*> Get::find_functionality("theme_installer")
		if (installer && installer->getStatus() != GET)
		{
			snprintf(path, sizeof(path), ROOT_PATH "%s", installer->getBinary().c_str()+1);
			successLaunch = this->themeInstall(path);
		}
		else
		{
			successLaunch = true;
			this->getSupported();
		}
	}
	else
	{
		// Final check if path actually exists
		if ((file = fopen(path, "r")))
		{
			fclose(file);
			printf("Path OK, Launching...\n");
			successLaunch = this->launchFile(path, path);
		}
		else
			successLaunch = false;
	}

	if (!successLaunch)
	{
		// printf("Failed to launch.");
		errorText = new TextElement(i18n("errors.applaunch"), 24, &red, false, 300);
		errorText->position(970, 430);
		super::append(errorText);
		this->canLaunch = false;
	}

}

void AppDetails::getSupported()
{
	auto installer = get->lookup("NXthemes_Installer");
	if (installer)
		RootDisplay::switchSubscreen(new AppDetails(installer.value(), appList));
}

void AppDetails::back()
{
	if (this->operating) return;

	// pantalla de la cola que aun no empezo: se detiene la cola y el componente sigue pendiente
	if (this->queueMode && this->queueAutoStart)
	{
		HBAS::InstallQueue::requeueCurrent();
		HBAS::InstallQueue::st().running = false;
	}

	RootDisplay::switchSubscreen(nullptr);
}

// ---------------------------------------------------------------------------
// Cola de instalaciones (ver InstallQueue.hpp)
// ---------------------------------------------------------------------------
std::string AppDetails::queueLabel() const
{
	return HBAS::InstallQueue::contains(this->package->getPackageName()) ? "Quitar de la cola" : "Añadir a la cola";
}

void AppDetails::toggleQueue()
{
	if (this->operating || this->queueMode || !this->canQueue)
		return;

	auto* md = (MainDisplay*)RootDisplay::mainDisplay;
	const std::string name = this->package->getPackageName();

	if (HBAS::InstallQueue::st().running)
	{
		md->showFullscreenPrompt("Cola en curso", "No se puede cambiar la cola mientras se esta instalando", false);
		return;
	}

	if (HBAS::InstallQueue::contains(name))
	{
		HBAS::InstallQueue::removeByName(name);
	}
	else
	{
		if (HBAS::InstallQueue::count() >= HBAS::InstallQueue::kMaxItems)
		{
			md->showFullscreenPrompt("Cola llena",
			                         "La cola admite hasta " + std::to_string(HBAS::InstallQueue::kMaxItems) +
			                             " componentes.\n\nInicia la cola o quita alguno desde\nHerramientas -> Cola de descargas",
			                         false);
			return;
		}

		// lo que normalmente se pregunta al descargar se pregunta ahora, para que
		// la cola despues corra sola sin detenerse
		if (!this->package->getNotice().empty())
		{
			if (!md->showFullscreenPrompt("Aviso", this->package->getNotice(), true))
				return;
		}
		int option = -1;
		if (this->package->hasLanguageOptions())
		{
			option = askLanguage();
			if (option < 0)
				return;
		}
		HBAS::InstallQueue::add(*this->package, option, this->appList);
	}

	queueBtn.updateText(queueLabel());
	layoutFooter();
}

AppDetails* AppDetails::makeQueued(AppList* list)
{
	auto& q = HBAS::InstallQueue::st();
	if (q.items.empty() || !list)
		return nullptr;

	HBAS::InstallQueue::Item it = q.items.front();
	q.items.erase(q.items.begin());
	q.current = it;
	q.hasCurrent = true;
	q.keepAlive.push_back(it.package); // la pantalla guarda un puntero: debe seguir viva hasta que termine la tanda

	AppDetails* d = new AppDetails(*it.package, list, nullptr);
	d->queueMode = true;
	d->queueAutoStart = true;
	d->queueOption = it.option;
	return d;
}

void AppDetails::startQueue(AppList* list)
{
	auto& q = HBAS::InstallQueue::st();
	if (q.running || q.items.empty() || !list)
		return;

	q.keepAlive.clear(); // de la tanda anterior (ya no hay pantallas que las usen)
	q.outcomes.clear();
	q.hasCurrent = false;
	q.total = (int)q.items.size();
	q.running = true;

	AppDetails* first = makeQueued(list);
	if (first)
		RootDisplay::switchSubscreen(first);
	else
		q.running = false;
}

void AppDetails::queueRecord(int kind, const std::string& detail)
{
	HBAS::InstallQueue::Outcome o;
	o.title = this->package->getTitle();
	o.kind = kind;
	// solo la primera linea y corta: el resumen final lista todos los componentes
	o.detail = detail.substr(0, detail.find('\n'));
	if (o.detail.size() > 80)
		o.detail.resize(80);
	HBAS::InstallQueue::st().outcomes.push_back(o);
}

void AppDetails::queueAdvance(bool stopped)
{
	auto& q = HBAS::InstallQueue::st();

	if (stopped)
		HBAS::InstallQueue::requeueCurrent(); // cancelado: queda al principio para reintentarlo
	else
		q.hasCurrent = false;

	// quedan pendientes: se abre la pantalla del siguiente
	if (!stopped && !q.items.empty())
	{
		AppDetails* next = makeQueued(this->appList);
		if (next)
		{
			RootDisplay::switchSubscreen(next);
			return;
		}
	}

	// fin de la tanda: resumen
	q.running = false;
	int ok = 0, bad = 0, skipped = 0;
	std::string lines;
	for (const auto& o : q.outcomes)
	{
		const char* tag = o.kind == 0 ? "OK" : (o.kind == 1 ? "FALLO" : "OMITIDO");
		if (o.kind == 0)
			ok++;
		else if (o.kind == 1)
			bad++;
		else
			skipped++;
		std::string t = HBAS::InstallQueue::shortText(o.title, 34);
		lines += std::string(tag) + " - " + t;
		if (!o.detail.empty())
			lines += " (" + o.detail + ")";
		lines += "\n";
	}

	std::string msg = std::to_string(ok) + " instalados, " + std::to_string(bad) + " con fallo, " +
	                  std::to_string(skipped) + " omitidos\n\n" + lines;
	if (!q.items.empty())
		msg += "\nQuedan " + std::to_string(q.items.size()) + " en la cola (Herramientas -> Cola de descargas)";

	((MainDisplay*)RootDisplay::mainDisplay)->showFullscreenPrompt(stopped ? "Cola detenida" : "Cola terminada", msg, false);

	// no se libera q.keepAlive aqui: esta pantalla sigue dibujandose un cuadro mas y usa su paquete
	q.outcomes.clear();
	RootDisplay::switchSubscreen(nullptr);
	this->appList->update();
}

void AppDetails::moreByAuthor()
{
	const char* author = this->package->getAuthor().c_str();
	appList->applySearch(std::string(author));
	RootDisplay::switchSubscreen(nullptr);
}

void AppDetails::leaveFeedback()
{
	RootDisplay::switchSubscreen(new Feedback(*(this->package)));
}

bool AppDetails::process(InputEvents* event)
{
	if (event->isTouchDown())
		this->dragging = true;

	// pantalla abierta por la cola: se deja dibujar unos cuadros (la barra de progreso
	// solo se actualiza si la pantalla ya se dibujo al menos una vez) y luego instala sola
	if (this->queueAutoStart && !this->operating)
	{
		if (++this->queueFrames < 3)
			return true;
		this->proceed();
		return true;
	}

	if (this->operating) return false;

	if (content.showingScreenshot)
	{
		// if the screenshot is displayed, it's kind of like a second subscreen, and eats all inputs
		// TODO: this is a pattern chesto should handle better (like a stack of subscreens)
		return elements[elements.size() - 1]->process(event);
	}
	return super::process(event);
}

void AppDetails::preInstallHook()
{
// if on wii u and installing ourselves, we need to unmount our WUHB and exit after
#if defined(__WIIU__)
	if (this->package->getPackageName() == APP_SHORTNAME)
	{
		RPXLoaderStatus ret = RPXLoader_InitLibrary();
		if (ret == RPX_LOADER_RESULT_SUCCESS)
		{
			// unmount ourselves
			RPXLoader_UnmountCurrentRunningBundle();
		}
	}
#endif
}

bool AppDetails::themeInstall(char* installerPath)
{
	std::string ManifestPathInternal = "manifest.install";
	std::string ManifestPath = get->mPkg_path + this->package->getPackageName() + "/" + ManifestPathInternal;

	std::vector<std::string> themePaths;

	if (!package->manifest.isValid()) {
		package->manifest = Manifest(ManifestPath, ROOT_PATH);
	}

	if (package->manifest.isValid())
	{
		auto entries = package->manifest.getEntries();
		for (size_t i = 0; i <= entries.size() - 1; i++)
		{
			if (entries[i].operation == MUPDATE && entries[i].extension == "nxtheme")
			{
				printf("Found nxtheme\n");
				themePaths.push_back(entries[i].path);
			}
		}
	}
	else
	{
		printf("--> ERROR: no manifest found/manifest invalid at %s\n", ManifestPath.c_str());
		return false;
	}

	std::string themeArg = "installtheme=";
	for (int i = 0; i < (int)themePaths.size(); i++)
	{
		if (i == (int)themePaths.size() - 1)
		{
			themeArg.append(themePaths[i]);
		}
		else
		{
			themeArg.append(themePaths[i]);
			themeArg.append(",");
		}
	}
	printf("Theme Install: %s\n", themeArg.c_str());
	size_t index = 0;
	while (true)
	{
		index = themeArg.find(" ", index);
		if (index == std::string::npos) break;
		themeArg.replace(index, 1, "(_)");
	}
	char args[strlen(installerPath) + themeArg.size() + 8];
	snprintf(args, sizeof(args), "%s %s", installerPath, themeArg.c_str()+1);

	return this->launchFile(installerPath, args);
}

bool AppDetails::launchFile(char* path, char* context)
{
#if defined(SWITCH)
	// If setnexload works without problems, quit to make loader open next nro
	if (R_SUCCEEDED(envSetNextLoad(path, context)))
	{
		RootDisplay::mainDisplay->requestQuit();
		return true;
	}
#elif defined(__WIIU__)
	RPXLoaderStatus ret = RPXLoader_InitLibrary();
	if (ret == RPX_LOADER_RESULT_SUCCESS)
	{
		return RPXLoader_LaunchHomebrew(path) == RPX_LOADER_RESULT_SUCCESS;
	}
#endif
	printf("Would have launched %s, but not implemented on this platform\n", path);
	return false;
}

void AppDetails::postInstallHook()
{
	networking_callback = nullptr;
	libget_status_callback = nullptr;

	if (quitAfterInstall) {
		RootDisplay::mainDisplay->requestQuit();
	}
}

void AppDetails::render(Element* parent)
{
	if (this->parent == NULL)
		this->parent = parent;

	// avanzan las consultas de red de esta pantalla (sin hilos); si alguna termino se rehace el panel
	rangeprobe::tick();
	if ((rangeShared && rangeShared->state.load() != rangeShown) ||
	    (updateShared && updateShared->state.load() != updateShown))
		refreshDetails();

	// pantalla de descanso: en lugar de la interfaz se dibuja solo el cuadro negro
	if (gRestMode && this->operating)
	{
		renderRestFrame();
		return;
	}

	// Panel derecho: ancho ajustado para alinearse con los botones (SCREEN_WIDTH - 310)
	// se le da un margen extra de 20px para que el texto no quede pegado al borde
	int rightPanelX = SCREEN_WIDTH - 310 - 20;
	int rightPanelW = SCREEN_WIDTH - rightPanelX;

	// 1. Fondo del panel de contenido (toda la pantalla menos el panel derecho)
	CST_Rect contentDimens = { 0, 0, rightPanelX, SCREEN_HEIGHT };
	CST_SetDrawColor(RootDisplay::renderer, HBAS::ThemeManager::background);
	CST_FillRect(RootDisplay::renderer, &contentDimens);

	// 2. Fondo del panel derecho (detalles: autor, version, tamaño, botones)
	// usa el color del sidebar para diferenciarse visualmente del panel de contenido
	CST_Rect rightPanelDimens = { rightPanelX, 0, rightPanelW, SCREEN_HEIGHT };
	CST_Color rightPanelColor = {
		HBAS::ThemeManager::sidebarColor.r,
		HBAS::ThemeManager::sidebarColor.g,
		HBAS::ThemeManager::sidebarColor.b,
		0xff
	};
	CST_SetDrawColor(RootDisplay::renderer, rightPanelColor);
	CST_FillRect(RootDisplay::renderer, &rightPanelDimens);

#if defined(_3DS) || defined(_3DS_MOCK)
	// draw all elements
	super::render(parent);
#else
	// necesario para que xAbs/yAbs esten al dia (antes lo hacia super::render)
	this->recalcPosition(parent);

	auto isFooterButton = [this](Element* e) {
		return e == &download || e == &removeBtn || e == &cancel || (start != nullptr && e == start);
	};

	// 3. Contenido (banner, textos, capturas) y panel de detalles: recortados para que
	// nunca dibujen encima de la barra inferior al hacer scroll
	CST_Rect clip = { 0, 0, SCREEN_WIDTH, SCREEN_HEIGHT - SIDEBAR_FOOTER_HEIGHT };
	SDL_RenderSetClipRect(RootDisplay::renderer, &clip);
	for (Element* e : elements)
		if (e == &details || e == &sdFree || e == &sdFreeVal || e == &installedTag || e == &sdMode || e == &sdNeed || e == &sdNeedVal || e == &content)
			e->render(this);
	SDL_RenderSetClipRect(RootDisplay::renderer, NULL);

	// 4. Barra inferior (mismos colores y linea que la de la lista)
	CST_Rect footerRect = { 0, SCREEN_HEIGHT - SIDEBAR_FOOTER_HEIGHT, SCREEN_WIDTH, SIDEBAR_FOOTER_HEIGHT };
	CST_SetDrawColor(RootDisplay::renderer, HBAS::ThemeManager::sidebarFooterBg);
	CST_FillRect(RootDisplay::renderer, &footerRect);
	CST_Rect footerLineRect = { 0, SCREEN_HEIGHT - SIDEBAR_FOOTER_HEIGHT, SCREEN_WIDTH, SIDEBAR_FOOTER_LINE };
	CST_SetDrawColor(RootDisplay::renderer, FooterStyle::lineColor());
	CST_FillRect(RootDisplay::renderer, &footerLineRect);

	// 5. Botones de la barra
	for (Element* e : elements)
		if (isFooterButton(e))
			e->render(this);

	// 6. Todo lo demas (barra de progreso, avisos, captura a pantalla completa...)
	// va encima de la barra, sin recorte
	for (Element* e : elements)
		if (e != &details && e != &sdFree && e != &sdFreeVal && e != &installedTag && e != &sdMode && e != &sdNeed && e != &sdNeedVal && e != &content && !isFooterButton(e))
			e->render(this);
#endif
}

int AppDetails::updatePopupStatus(int status, int num, int num_total)
{
	auto screen = RootDisplay::subscreen;
	std::stringstream statusText;

	if (screen != NULL)
	{
		AppDetails* popup = (AppDetails*)screen;
		Package* package = popup->package;

		// 0..4 de siempre, 5 (analizando) sigue sin mostrarse, 6 = instalacion directa
		if (status < 0 || (status >= 5 && status != STATUS_DIRECT)) return 0;
		std::string statuses[7] = {
			i18n("details.download.verb") + " ",
			"Extrayendo ",
			i18n("details.remove.verb") + " ",
			i18n("details.reloading"),
			i18n("details.syncing") + " ",
			i18n("details.analyzing") + " ",
			"Instalacion directa de "
		};

		statusText << statuses[status];

		if (status <= STATUS_REMOVING || status == STATUS_DIRECT)
			statusText << package->getTitle();

		statusText << "...";

		if (num_total != 1)
		{
			// num_total for this operation isn't 1, so let's display a counter in parens
			// (for instance, with multiple repos)
			statusText << " (" << num << "/" << num_total << ")";
		}

		popup->downloadStatus.setText(statusText.str());
		popup->downloadStatus.update();

		// el medidor solo tiene sentido en la fase de descarga
		// (en la instalacion directa se baja y se instala a la vez, asi que tambien se muestra)
		popup->showSpeed = (status == STATUS_DOWNLOADING || status == STATUS_DIRECT);
		popup->restSpeedStr = (status == 1) ? "Extrayendo" : " "; // 1 = extraccion
		gSpeedLastTick = 0;
		if (!popup->showSpeed)
		{
			popup->downloadSpeed.setText(" ");
			popup->downloadSpeed.update();
		}
	}
	return 0;
}

void AppDetails::pollCancelHook()
{
	pollCancel(false);
}

void AppDetails::pollCancel(bool force)
{
	AppDetails* popup = (AppDetails*)RootDisplay::subscreen;
	if (popup == NULL || !popup->operating || popup->parent == NULL)
		return;
	// al borrar ya hubo confirmacion: B no cancela (ni se atiende desde aqui)
	if (gOpIsUninstall)
		return;

	int now = CST_GetTicks();
	if (!force && now - gLastPollTick < 60)
		return;
	gLastPollTick = now;

	// atender los eventos pendientes (como antes) y seguir el boton B
	InputEvents events;
	bool woke = false;
	while (events.update())
	{
		if (gRestMode)
		{
			// pantalla de descanso: cualquier boton o toque la despierta; ese evento
			// no se reenvia a la interfaz (no dispara nada por accidente)
			const int anyButton = A_BUTTON | B_BUTTON | X_BUTTON | Y_BUTTON | START_BUTTON | SELECT_BUTTON |
			                      L_BUTTON | R_BUTTON | ZL_BUTTON | ZR_BUTTON | UP_BUTTON | DOWN_BUTTON |
			                      LEFT_BUTTON | RIGHT_BUTTON;
			if (events.pressed(anyButton) || events.isTouchDown())
			{
				gRestMode = false;
				gBHeldSince = 0;
				woke = true;
			}
			continue;
		}
		if (events.pressed(START_BUTTON) && popup->restAllowed)
		{
			gRestMode = true;
			gBHeldSince = 0; // un B sostenido no debe cancelar mientras la pantalla esta apagada
			RootDisplay::mainDisplay->render(NULL); // apagar ya, sin esperar al siguiente avance
			continue;
		}

		if (events.pressed(B_BUTTON))
		{
			if (gBHeldSince == 0)
				gBHeldSince = now ? now : 1;
		}
		else if (events.released(B_BUTTON))
			gBHeldSince = 0;

		RootDisplay::mainDisplay->process(&events);
	}

	if (woke)
	{
		gLastHintSecs = -2; // que el aviso de cancelar se redibuje
		RootDisplay::mainDisplay->render(NULL);
	}

	// cuanto lleva presionada (si se solto antes de tiempo, no pasa nada)
	int secs = -1; // -1: sin cuenta regresiva
	if (gBHeldSince != 0)
	{
		int held = now - gBHeldSince;
		if (held >= CANCEL_HOLD_MS)
			libget_cancel_request();
		else if (held >= 300)
			secs = (CANCEL_HOLD_MS - held + 999) / 1000; // 5..1
	}
	if (libget_cancelled())
		secs = 0;

	if (secs != gLastHintSecs)
	{
		gLastHintSecs = secs;
		if (secs < 0)
			popup->showHintIdle();
		else if (secs == 0)
			popup->showHintText("Cancelando...");
		else
			popup->showHintText("Cancelando en " + std::to_string(secs) + "  (suelta B para continuar)");

		// que se vea aunque la operacion no este reportando progreso
		RootDisplay::mainDisplay->render(NULL);
	}
}

int AppDetails::updateCurrentlyDisplayedPopup(void* clientp, double dlnow)
{
	(void)clientp;

	// ya cancelado: devolver != 0 hace que curl (y la descarga por tramos) aborten
	if (libget_cancelled())
		return 1;

	int now = CST_GetTicks();
	int diff = now - AppDetails::lastFrameTime;

	double amount = dlnow;

	// don't update the GUI too frequently here, it slows down downloading
	// and extracting (every redraw takes real time, and while extracting thousands
	// of small files this callback is called for each one of them).
	// (never return early if it's 100% done)
	if (diff < 120 && amount != 1)
		return 0;

	// revisar B (5 s para cancelar) y atender eventos pendientes
	pollCancel(true);
	if (libget_cancelled())
		return 1;

	AppDetails* popup = (AppDetails*)RootDisplay::subscreen;

	// Reportar actividad del usuario para resetear el temporizador de
	// atenuado de pantalla, sin desactivar el sleep permanentemente.
	// Esto evita que la pantalla se atenúe durante descargas largas.
#if defined(SWITCH)
	appletReportUserIsActive();
#endif

	// update the amount
	if (popup != NULL)
	{
		popup->downloadProgress.percent = amount;

		// actualizar el texto del porcentaje (0-100%)
		int percentInt = (int)(amount * 100);
		if (percentInt < 0) percentInt = 0;
		if (percentInt > 100) percentInt = 100;
		popup->restPercentStr = std::to_string(percentInt) + "%";
		popup->downloadPercent.setText(std::to_string(percentInt) + "%");
		popup->downloadPercent.update();
		popup->downloadPercent.constrain(ALIGN_CENTER_HORIZONTAL, 0);

		// velocidad: se recalcula cada ~1 s con los bytes recibidos; se suaviza para que no salte
		if (popup->showSpeed)
		{
			const unsigned long long bytes = g_libget_net_bytes.load(std::memory_order_relaxed);
			if (gSpeedLastTick == 0 || bytes < gSpeedLastBytes)
			{
				gSpeedLastTick = now;
				gSpeedLastBytes = bytes;
				gSpeedMBs = 0.0;
			}
			else if (now - gSpeedLastTick >= 1000)
			{
				const double inst = (double)(bytes - gSpeedLastBytes) / 1048576.0 / ((now - gSpeedLastTick) / 1000.0);
				gSpeedMBs = (gSpeedMBs <= 0.0) ? inst : gSpeedMBs * 0.5 + inst * 0.5;
				gSpeedLastTick = now;
				gSpeedLastBytes = bytes;

				char buf[80];
				const int conns = g_libget_net_conns.load(std::memory_order_relaxed);
				snprintf(buf, sizeof(buf), "%.1f MB/s  |  %d %s", gSpeedMBs, conns, conns == 1 ? "conexion" : "conexiones");
				{
					char rbuf[32];
					snprintf(rbuf, sizeof(rbuf), "%.1f MB/s", gSpeedMBs);
					popup->restSpeedStr = rbuf;
				}
				popup->downloadSpeed.setText(buf);
				popup->downloadSpeed.update();
				popup->downloadSpeed.constrain(ALIGN_CENTER_HORIZONTAL, 0);
			}
		}

		// force render the element right here (and it's progress bar too)
		if (popup->parent != NULL)
			RootDisplay::mainDisplay->render(NULL);
	}

	AppDetails::lastFrameTime = CST_GetTicks();

	return libget_cancelled() ? 1 : 0;
}
