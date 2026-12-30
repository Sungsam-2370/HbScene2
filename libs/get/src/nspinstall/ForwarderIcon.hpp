#pragma once

// ---------------------------------------------------------------------------
// Ajuste del icono del forwarder, igual que hace Sphaira (image.cpp): se decodifica
// la imagen (JPEG o PNG), se escala a 256x256 con stb_image_resize2 y se guarda de
// nuevo como JPEG base con stb_image_write. Asi forwarder.jpg puede tener cualquier
// tamano; el menu de inicio exige 256x256, JPEG sin metadatos y menos de 0x20000 bytes.
//
// stb (dominio publico) se incluye en modo "static" y la implementacion se compila
// en el archivo que incluya este header (solo AppDetails.cpp), asi no choca con
// ninguna otra copia de stb que traiga una libreria.
// Todo es "static inline": cada .cpp que lo incluya lleva su propia copia, sin choques.
// ---------------------------------------------------------------------------

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#define STB_IMAGE_STATIC
#define STBI_NO_STDIO
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STB_IMAGE_IMPLEMENTATION
#include "stb/stb_image.h"

#define STBIW_WINDOWS_UTF8_NO
#define STB_IMAGE_WRITE_STATIC
#define STBI_WRITE_NO_STDIO
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb/stb_image_write.h"

#define STB_IMAGE_RESIZE_STATIC
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb/stb_image_resize2.h"

#include "ForwarderBuilder.hpp"

namespace fwdicon {

constexpr int kIconSize = 256;
constexpr std::size_t kMaxIconBytes = 0x20000; // el control NCA acepta menos de esto
constexpr int kMaxSide = 4096;                 // limite de la imagen de entrada (evita agotar la memoria)

namespace detail {
static inline void writeCb(void* ctx, void* data, int size)
{
	auto* v = static_cast<std::vector<std::uint8_t>*>(ctx);
	const auto* p = static_cast<const std::uint8_t*>(data);
	v->insert(v->end(), p, p + size);
}
} // namespace detail

// Deja `out` listo para icon_AmericanEnglish.dat. false = no se pudo (motivo en `why`).
static inline bool normalize(const std::vector<std::uint8_t>& in, std::vector<std::uint8_t>& out, std::string& why)
{
	out.clear();

	// ya es un JPEG base de 256x256: solo se le quitan los metadatos (sin recomprimir)
	if (fwdbuild::prepareIcon(in, out, why))
		return true;
	out.clear();

	if (in.empty() || in.size() > 0x1000000)
	{
		why = "imagen vacia o demasiado grande";
		return false;
	}
	int w = 0, h = 0, ch = 0;
	if (!stbi_info_from_memory(in.data(), (int)in.size(), &w, &h, &ch))
	{
		why = "formato de imagen no reconocido (usa JPEG o PNG)";
		return false;
	}
	if (w <= 0 || h <= 0 || w > kMaxSide || h > kMaxSide)
	{
		why = "la imagen es demasiado grande (maximo 4096x4096)";
		return false;
	}

	int x = 0, y = 0, c = 0;
	unsigned char* px = stbi_load_from_memory(in.data(), (int)in.size(), &x, &y, &c, 4);
	if (!px)
	{
		why = "no se pudo decodificar la imagen";
		return false;
	}

	// recorte central a cuadrado para no deformar la imagen
	const int side = x < y ? x : y;
	const int ox = (x - side) / 2, oy = (y - side) / 2;
	std::vector<std::uint8_t> square;
	const unsigned char* src = px;
	int srcStride = x * 4;
	if (side != x || side != y)
	{
		square.resize((std::size_t)side * side * 4);
		for (int r = 0; r < side; r++)
			std::memcpy(square.data() + (std::size_t)r * side * 4, px + ((std::size_t)(oy + r) * x + ox) * 4, (std::size_t)side * 4);
		src = square.data();
		srcStride = side * 4;
	}

	std::vector<std::uint8_t> rgba((std::size_t)kIconSize * kIconSize * 4);
	if (side == kIconSize)
		for (int r = 0; r < kIconSize; r++)
			std::memcpy(rgba.data() + (std::size_t)r * kIconSize * 4, src + (std::size_t)r * srcStride, (std::size_t)kIconSize * 4);
	else if (!stbir_resize_uint8_linear(src, side, side, srcStride, rgba.data(), kIconSize, kIconSize, kIconSize * 4, STBIR_RGBA))
	{
		stbi_image_free(px);
		why = "fallo al redimensionar la imagen";
		return false;
	}
	stbi_image_free(px);

	// calidad 93 como Sphaira; si pesa demasiado se baja hasta que quepa
	for (int q : {93, 85, 75, 60, 45})
	{
		out.clear();
		if (!stbi_write_jpg_to_func(detail::writeCb, &out, kIconSize, kIconSize, 4, rgba.data(), q))
		{
			why = "fallo al guardar el icono como JPEG";
			out.clear();
			return false;
		}
		if (out.size() < kMaxIconBytes)
			return true;
	}
	out.clear();
	why = "el icono pesa demasiado incluso comprimido";
	return false;
}

} // namespace fwdicon
