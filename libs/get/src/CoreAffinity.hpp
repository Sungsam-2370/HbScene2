#pragma once

// ---------------------------------------------------------------------------
// Reparto de hilos entre los nucleos de la CPU (solo Switch).
//
// La app puede usar los nucleos 0, 1 y 2. El hilo principal (que ademas dibuja
// la pantalla y atiende los botones) trabaja en el 0. Los hilos que escriben a
// la SD o descomprimen se mandan a otros nucleos para no competir con el:
//   - nucleo 1: escritura a la SD (descarga y extraccion)
//   - nucleo 2: descompresion (instalacion directa)
//
// Es solo una preferencia: si el sistema la rechaza no pasa nada, el hilo sigue
// donde estaba. En otras plataformas no hace nada. Todo inline, sin .cpp, para
// no tocar el Makefile.
// ---------------------------------------------------------------------------

#if defined(SWITCH)
#include <switch.h>
#endif

inline void libget_pin_thread_to_core(int core)
{
#if defined(SWITCH)
	if (core < 0 || core > 2)
		return;
	svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
#else
	(void)core;
#endif
}

#define LIBGET_CORE_DISK_WRITER 1
#define LIBGET_CORE_DECOMPRESS  2
