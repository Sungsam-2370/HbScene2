#pragma once

// ---------------------------------------------------------------------------
// Constructor de forwarders (NCA de programa, de control y de metadatos).
//
// Es un puerto de la parte que crea los NCA de Sphaira (source/owo.cpp, GPLv3,
// que a su vez se basa en hacbrewpack y yati) combinado con los parches de NPDM y
// NACP de nspfwd. No usa libnx: recibe el SHA-256 y el cifrado de la cabecera
// como funciones (ver Crypto), asi que se puede compilar y probar en una PC.
// La parte que toca la consola (clave, NCM, registro) esta en ForwarderInstall.cpp.
//
// Todo inline, sin .cpp, para no tocar el Makefile.
// ---------------------------------------------------------------------------

#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace fwdbuild {

// ---------- tipos publicos --------------------------------------------------

struct Crypto
{
	// SHA-256 de len bytes; out mide 32 bytes
	void (*sha256)(void* out, const void* data, std::size_t len) = nullptr;
	// cifra in situ la cabecera de 0xC00 bytes (AES-128-XTS, sectores de 0x200)
	void (*encryptHeader)(void* header, std::size_t len, void* user) = nullptr;
	void* user = nullptr;
};

enum AddressSpace : int
{
	kBit32 = 0,
	kBit36 = 1,
	kBit32NoAlias = 2,
	kBit39 = 3,
};

struct Params
{
	std::string name;     // NACP: nombre (todos los idiomas)
	std::string author;   // NACP: autor
	std::string version;  // NACP: version que muestra el menu (max 15 bytes)
	std::string nroPath;  // "sdmc:/switch/app/app.nro"
	std::uint64_t titleId = 0;
	int addressSpace = kBit36;
	int cores = 3;        // 3 o 4
	bool svcDebug = true;
	std::vector<std::uint8_t> icon; // JPEG 256x256 ya validado; vacio = sin icono
	const std::uint8_t* mainData = nullptr; // plantilla exefs/main
	std::size_t mainSize = 0;
	const std::uint8_t* npdmData = nullptr; // plantilla exefs/main.npdm
	std::size_t npdmSize = 0;
};

struct Nca
{
	std::vector<std::uint8_t> data;
	std::uint8_t ncmContentType = 0; // NcmContentType (Meta=0, Program=1, Control=3)
	std::uint8_t idOffset = 0;
	std::uint8_t hash[32] = {};      // SHA-256 del NCA; el content id son sus primeros 16 bytes
};

struct Built
{
	std::vector<Nca> ncas; // programa, control y, al final, metadatos
	std::uint64_t titleId = 0;
	std::vector<std::uint8_t> metaKey;    // NcmContentMetaKey (16 bytes)
	std::vector<std::uint8_t> metaDbData; // lo que se guarda en la base de datos de NCM
};

// Tipos de NCM (libnx NcmContentType)
enum : std::uint8_t
{
	kNcmMeta = 0,
	kNcmProgram = 1,
	kNcmControl = 3,
};

// ---------- utilidades ------------------------------------------------------

namespace detail {

inline void put16(std::uint8_t* p, std::uint16_t v) { std::memcpy(p, &v, 2); }
inline void put32(std::uint8_t* p, std::uint32_t v) { std::memcpy(p, &v, 4); }
inline void put64(std::uint8_t* p, std::uint64_t v) { std::memcpy(p, &v, 8); }
inline std::uint32_t get32(const std::uint8_t* p) { std::uint32_t v; std::memcpy(&v, p, 4); return v; }

// Igual que el BufHelper de Sphaira: escritura con posicion, crece segun haga falta.
struct Buf
{
	std::vector<std::uint8_t> buf;
	std::uint64_t offset = 0;

	void write(const void* data, std::uint64_t size)
	{
		if (offset + size > buf.size())
			buf.resize(offset + size);
		if (size)
			std::memcpy(buf.data() + offset, data, size);
		offset += size;
	}
	void write(const std::vector<std::uint8_t>& v) { write(v.data(), v.size()); }
	void seek(std::uint64_t where) { offset = where; }
	std::uint64_t tell() const { return offset; }
};

struct FileEntry
{
	std::string name; // con "/" delante en el romfs ("/nextNroPath")
	std::vector<std::uint8_t> data;
};
using FileEntries = std::vector<FileEntry>;

inline void addFile(FileEntries& e, const std::string& name, const void* data, std::size_t size)
{
	FileEntry f;
	f.name = name;
	f.data.resize(size);
	if (size)
		std::memcpy(f.data.data(), data, size);
	e.push_back(std::move(f));
}
inline void addFile(FileEntries& e, const std::string& name, const std::vector<std::uint8_t>& d)
{
	addFile(e, name, d.data(), d.size());
}
inline void addFile(FileEntries& e, const std::string& name, const std::string& s)
{
	addFile(e, name, s.data(), s.size());
}

// Igual que write_padding de Sphaira, con su detalle: si ya estaba alineado agrega un bloque completo.
inline std::uint64_t writePadding(Buf& b, std::uint64_t off, std::uint64_t block)
{
	const std::uint64_t size = block - (off % block);
	std::vector<std::uint8_t> pad(size);
	b.write(pad.data(), pad.size());
	return size;
}

inline std::uint64_t align64(std::uint64_t v, std::uint64_t a) { return (v + (a - 1)) & ~(a - 1); }
inline std::uint32_t align32(std::uint32_t v, std::uint32_t a) { return (v + (a - 1)) & ~(a - 1); }

// ---------- NPDM ------------------------------------------------------------

constexpr std::uint32_t kMetaFlagsOff = 0x0C;
constexpr std::uint32_t kMetaAci0OffsetField = 0x70;
constexpr std::uint32_t kAci0ProgramId = 0x10;
constexpr std::uint32_t kAci0KacField = 0x30;
constexpr std::uint32_t kAcidMagic = 0x200;
constexpr std::uint32_t kAcidProgramIdMin = 0x210;
constexpr std::uint32_t kAcidProgramIdMax = 0x218;
constexpr std::uint32_t kAcidKacField = 0x230;

inline std::uint32_t kernelFlagsWord(int cores)
{
	const std::uint32_t lowestPriority = cores == 4 ? 63 : 59;
	const std::uint32_t highestPriority = 28;
	const std::uint32_t lowestCpu = 0;
	const std::uint32_t highestCpu = cores == 4 ? 3 : 2;
	const std::uint32_t descriptor = (((highestCpu << 8) | lowestCpu) << 6 | highestPriority) << 6 | lowestPriority;
	return (descriptor << 4) | 0x7; // 3 nucleos: 0x020073B7, 4 nucleos: 0x030073F7
}

// Igual que npdm_patch_kc: cambia la primera palabra del KAC cuyo descriptor encaja.
inline bool patchKc(std::vector<std::uint8_t>& npdm, std::uint32_t off, std::uint32_t size, std::uint32_t bitmask, std::uint32_t value)
{
	const std::uint32_t pattern = (1u << bitmask) - 1;
	const std::uint32_t mask = (1u << bitmask) | pattern;
	const std::uint32_t end = off + size - (size % 4);
	for (std::uint32_t pos = off; pos < end; pos += 4)
	{
		const std::uint32_t word = get32(npdm.data() + pos);
		if ((word & mask) == pattern)
		{
			put32(npdm.data() + pos, (value | pattern));
			return true;
		}
	}
	return false;
}

inline bool patchNpdm(std::vector<std::uint8_t>& npdm, std::uint64_t titleId, int addressSpace, int cores, bool svcDebug, std::string& err)
{
	if (npdm.size() < 0x80 || std::memcmp(npdm.data(), "META", 4) != 0)
	{
		err = "la plantilla main.npdm no es valida";
		return false;
	}
	const std::uint32_t aci0Off = get32(npdm.data() + kMetaAci0OffsetField);
	const std::uint32_t aci0Size = get32(npdm.data() + kMetaAci0OffsetField + 4);
	const std::uint32_t acidOff = get32(npdm.data() + kMetaAci0OffsetField + 8);
	const std::uint32_t acidSize = get32(npdm.data() + kMetaAci0OffsetField + 12);
	(void)aci0Size;
	(void)acidSize;
	if (aci0Off + 0x38 > npdm.size() || std::memcmp(npdm.data() + aci0Off, "ACI0", 4) != 0 ||
	    acidOff + 0x240 > npdm.size() || std::memcmp(npdm.data() + acidOff + kAcidMagic, "ACID", 4) != 0)
	{
		err = "la plantilla main.npdm no trae ACI0/ACID";
		return false;
	}
	const std::uint32_t aKacOff = aci0Off + get32(npdm.data() + aci0Off + kAci0KacField);
	const std::uint32_t aKacSize = get32(npdm.data() + aci0Off + kAci0KacField + 4);
	const std::uint32_t cKacOff = acidOff + get32(npdm.data() + acidOff + kAcidKacField);
	const std::uint32_t cKacSize = get32(npdm.data() + acidOff + kAcidKacField + 4);
	if (aKacOff + aKacSize > npdm.size() || cKacOff + cKacSize > npdm.size())
	{
		err = "el KAC de la plantilla se sale del archivo";
		return false;
	}

	// espacio de direcciones: bits 1-3 de meta.flags
	npdm[kMetaFlagsOff] = (std::uint8_t)((npdm[kMetaFlagsOff] & ~(0x7 << 1) & 0xFF) | ((addressSpace & 0x7) << 1));

	put64(npdm.data() + aci0Off + kAci0ProgramId, titleId);
	put64(npdm.data() + acidOff + kAcidProgramIdMin, titleId);
	put64(npdm.data() + acidOff + kAcidProgramIdMax, titleId);

	const std::uint32_t kf = kernelFlagsWord(cores) & ~0x7u; // patchKc vuelve a poner el patron
	const bool a = patchKc(npdm, aKacOff, aKacSize, 3, kf);
	const bool c = patchKc(npdm, cKacOff, cKacSize, 3, kf);
	if (!a || !c)
	{
		err = "la plantilla no tiene la palabra de kernel flags que hay que parchear";
		return false;
	}

	// svcDebug: bit 19 (force_debug) encendido, o el bit 18 (force_debug_prod) como en la plantilla base
	const std::uint32_t dbg = svcDebug ? (1u << 19) : (1u << 18);
	const bool d1 = patchKc(npdm, aKacOff, aKacSize, 16, dbg);
	const bool d2 = patchKc(npdm, cKacOff, cKacSize, 16, dbg);
	if (!d1 && !d2)
	{
		err = "la plantilla no tiene la palabra de debug_flags que hay que parchear";
		return false;
	}
	return true;
}

// ---------- NACP ------------------------------------------------------------

constexpr std::size_t kNacpSize = 0x4000;

inline bool makeNacp(std::vector<std::uint8_t>& nacp, const Params& p, std::string& err)
{
	constexpr std::size_t kTitleCount = 16, kTitleEntry = 0x300, kNameSize = 0x200, kAuthorSize = 0x100, kVersionSize = 0x10;
	if (p.name.empty())
	{
		err = "el nombre no puede estar vacio";
		return false;
	}
	if (p.name.size() >= kNameSize)
	{
		err = "el nombre es demasiado largo para el NACP";
		return false;
	}
	if (p.author.size() >= kAuthorSize)
	{
		err = "el autor es demasiado largo para el NACP";
		return false;
	}
	const std::string version = p.version.empty() ? std::string("1.0.0") : p.version;
	if (version.size() >= kVersionSize)
	{
		err = "la version es demasiado larga para el NACP (maximo 15 bytes)";
		return false;
	}

	nacp.assign(kNacpSize, 0);
	std::uint8_t* raw = nacp.data();
	put32(raw + 0x302C, 0x1); // supported_language_flag: AmericanEnglish (el icono es solo de ese idioma)
	for (std::size_t i = 0; i < kTitleCount; i++)
	{
		std::memcpy(raw + i * kTitleEntry, p.name.data(), p.name.size());
		std::memcpy(raw + i * kTitleEntry + kNameSize, p.author.data(), p.author.size());
	}
	std::memcpy(raw + 0x3060, version.data(), version.size());

	const std::uint64_t tid = p.titleId;
	raw[0x3025] = 0x00;           // startup_user_account: sin selector de perfil
	raw[0x3026] = 0x00;           // permitir cambiar de cuenta
	raw[0x3027] = 0x01;           // add_on_content_registration_type: bajo demanda
	raw[0x3034] = 0x00;           // screenshot: permitir
	raw[0x3035] = 0x02;           // video_capture: automatico
	raw[0x3036] = 0x00;           // data_loss_confirmation
	raw[0x3037] = 0x00;           // play_log_policy
	raw[0x30F0] = 0x02;           // logo_type
	raw[0x30F1] = 0x00;           // logo_handling
	put64(raw + 0x3038, tid);     // presence_group_id
	put64(raw + 0x3070, tid ^ 0x1000); // add_on_content_base_id
	put64(raw + 0x3078, tid);     // save_data_owner_id
	for (int i = 0; i < 8; i++)
		put64(raw + 0x30B0 + 8 * i, tid); // local_communication_id
	// tamanos de guardado: un forwarder no usa saves (ya estan en cero)
	return true;
}

// ---------- PFS0 / romfs / hashes --------------------------------------------

inline std::vector<std::uint8_t> buildPfs0(const FileEntries& entries)
{
	std::vector<std::uint8_t> strings;
	std::vector<std::uint8_t> table(entries.size() * 0x18, 0);
	std::uint64_t stringOffset = 0, dataOffset = 0;
	for (std::size_t i = 0; i < entries.size(); i++)
	{
		std::uint8_t* t = table.data() + i * 0x18;
		put64(t + 0, dataOffset);
		put64(t + 8, entries[i].data.size());
		put32(t + 0x10, (std::uint32_t)stringOffset);
		put32(t + 0x14, 0);
		strings.resize(stringOffset + entries[i].name.size() + 1, 0);
		std::memcpy(strings.data() + stringOffset, entries[i].name.c_str(), entries[i].name.size() + 1);
		dataOffset += entries[i].data.size();
		stringOffset += entries[i].name.size() + 1;
	}
	strings.resize((strings.size() + 0x1F) & ~std::size_t(0x1F), 0);

	Buf b;
	std::uint8_t header[0x10] = {};
	put32(header + 0, 0x30534650); // "PFS0"
	put32(header + 4, (std::uint32_t)entries.size());
	put32(header + 8, (std::uint32_t)strings.size());
	b.write(header, sizeof(header));
	b.write(table);
	b.write(strings);
	for (const auto& e : entries)
		b.write(e.data);
	return b.buf;
}

inline std::vector<std::uint8_t> hashBlocks(const Crypto& c, const std::vector<std::uint8_t>& src, std::uint32_t blockSize)
{
	Buf b;
	std::uint8_t hash[32];
	std::uint32_t readSize = blockSize;
	for (std::uint32_t i = 0; i < src.size(); i += readSize)
	{
		if (i + readSize >= src.size())
			readSize = (std::uint32_t)(src.size() - i);
		c.sha256(hash, src.data() + i, readSize);
		b.write(hash, sizeof(hash));
	}
	return b.buf;
}

inline std::vector<std::uint8_t> sha(const Crypto& c, const std::vector<std::uint8_t>& d)
{
	std::vector<std::uint8_t> h(32);
	c.sha256(h.data(), d.data(), d.size());
	return h;
}

constexpr std::uint32_t kIvfcBlock = 0x4000;
constexpr std::uint32_t kPfs0ExefsBlock = 0x10000;
constexpr std::uint32_t kPfs0MetaBlock = 0x1000;
constexpr std::uint32_t kRomfsEntryEmpty = 0xFFFFFFFF;
constexpr std::uint32_t kRomfsFileDataOff = 0x200;

inline std::uint32_t pathHash(std::uint32_t parent, const std::uint8_t* path, std::uint32_t start, std::uint32_t len)
{
	std::uint32_t hash = parent ^ 123456789;
	for (std::uint32_t i = 0; i < len; i++)
	{
		hash = (hash >> 5) | (hash << 27);
		hash ^= path[start + i];
	}
	return hash;
}

inline std::uint32_t hashTableCount(std::uint32_t n)
{
	if (n < 3)
		return 3;
	if (n < 19)
		return n | 1;
	std::uint32_t count = n;
	while (count % 2 == 0 || count % 3 == 0 || count % 5 == 0 || count % 7 == 0 || count % 11 == 0 || count % 13 == 0 || count % 17 == 0)
		count++;
	return count;
}

// romfs con todos los archivos en la raiz (los forwarders no usan carpetas)
inline std::vector<std::uint8_t> buildRomfs(const FileEntries& entries, std::uint64_t* outSize)
{
	const std::uint32_t numFiles = (std::uint32_t)entries.size();
	const std::uint32_t dirHashCount = hashTableCount(1);
	const std::uint32_t fileHashCount = hashTableCount(numFiles);
	const std::uint64_t dirHashSize = 4ull * dirHashCount;
	const std::uint64_t fileHashSize = 4ull * fileHashCount;
	const std::uint64_t dirTableSize = 0x18; // solo la raiz

	// offsets de cada archivo en la tabla y en la particion de datos
	std::vector<std::uint32_t> entryOffset(numFiles);
	std::vector<std::uint64_t> dataOffset(numFiles);
	std::uint64_t fileTableSize = 0, partition = 0;
	std::uint32_t eo = 0;
	for (std::uint32_t i = 0; i < numFiles; i++)
	{
		partition = align64(partition, 0x10);
		dataOffset[i] = partition;
		partition += entries[i].data.size();
		entryOffset[i] = eo;
		const std::uint32_t nameLen = (std::uint32_t)entries[i].name.size() - 1; // sin la "/"
		const std::uint32_t entrySize = 0x20 + align32(nameLen, 4);
		eo += entrySize;
		fileTableSize += entrySize;
	}

	std::vector<std::uint32_t> dirHash(dirHashCount, kRomfsEntryEmpty);
	std::vector<std::uint32_t> fileHash(fileHashCount, kRomfsEntryEmpty);
	std::vector<std::uint8_t> dirTable(dirTableSize, 0);
	std::vector<std::uint8_t> fileTable(fileTableSize, 0);

	for (std::uint32_t i = 0; i < numFiles; i++)
	{
		std::uint8_t* e = fileTable.data() + entryOffset[i];
		const std::uint32_t nameLen = (std::uint32_t)entries[i].name.size() - 1;
		put32(e + 0x00, 0); // parent: la raiz
		put32(e + 0x04, i + 1 < numFiles ? entryOffset[i + 1] : kRomfsEntryEmpty); // sibling
		put64(e + 0x08, dataOffset[i]);
		put64(e + 0x10, entries[i].data.size());
		const std::uint32_t h = pathHash(0, (const std::uint8_t*)entries[i].name.c_str(), 1, nameLen);
		put32(e + 0x18, fileHash[h % fileHashCount]); // nextHash
		fileHash[h % fileHashCount] = entryOffset[i];
		put32(e + 0x1C, nameLen);
		std::memcpy(e + 0x20, entries[i].name.c_str() + 1, nameLen);
	}

	// directorio raiz
	{
		std::uint8_t* d = dirTable.data();
		put32(d + 0x00, 0);                 // parent
		put32(d + 0x04, kRomfsEntryEmpty);  // sibling
		put32(d + 0x08, kRomfsEntryEmpty);  // childDir
		put32(d + 0x0C, numFiles ? entryOffset[0] : kRomfsEntryEmpty); // childFile
		const std::uint32_t h = pathHash(0, nullptr, 0, 0);
		put32(d + 0x10, dirHash[h % dirHashCount]); // nextHash
		dirHash[h % dirHashCount] = 0;
		put32(d + 0x14, 0); // nameLen
	}

	const std::uint64_t dirHashOff = align64(partition + kRomfsFileDataOff, 4);
	const std::uint64_t dirTableOff = dirHashOff + dirHashSize;
	const std::uint64_t fileHashOff = dirTableOff + dirTableSize;
	const std::uint64_t fileTableOff = fileHashOff + fileHashSize;

	Buf b;
	std::uint8_t hdr[0x50] = {};
	put64(hdr + 0x00, 0x50);
	put64(hdr + 0x08, dirHashOff);
	put64(hdr + 0x10, dirHashSize);
	put64(hdr + 0x18, dirTableOff);
	put64(hdr + 0x20, dirTableSize);
	put64(hdr + 0x28, fileHashOff);
	put64(hdr + 0x30, fileHashSize);
	put64(hdr + 0x38, fileTableOff);
	put64(hdr + 0x40, fileTableSize);
	put64(hdr + 0x48, kRomfsFileDataOff);
	b.write(hdr, sizeof(hdr));

	for (std::uint32_t i = 0; i < numFiles; i++)
	{
		b.seek(dataOffset[i] + kRomfsFileDataOff);
		b.write(entries[i].data);
	}
	b.seek(dirHashOff);
	b.write(dirHash.data(), dirHashSize);
	b.write(dirTable);
	b.write(fileHash.data(), fileHashSize);
	b.write(fileTable);

	b.seek(b.buf.size());
	*outSize = b.tell();
	writePadding(b, b.tell(), kIvfcBlock);
	return b.buf;
}

inline std::vector<std::uint8_t> ivfcLevel(const Crypto& c, const std::vector<std::uint8_t>& src)
{
	Buf b;
	std::uint8_t hash[32];
	std::uint64_t readSize = kIvfcBlock;
	for (std::uint32_t i = 0; i < src.size(); i += (std::uint32_t)readSize)
	{
		if (i + readSize >= src.size())
			readSize = src.size() - i;
		c.sha256(hash, src.data() + i, (std::size_t)readSize);
		b.write(hash, sizeof(hash));
	}
	writePadding(b, b.tell(), kIvfcBlock);
	return b.buf;
}

// ---------- NCA --------------------------------------------------------------

constexpr std::size_t kNcaHeaderSize = 0xC00;
// offsets dentro de la cabecera de 0xC00 bytes
constexpr std::size_t kHdrMagic = 0x200;
constexpr std::size_t kHdrDistribution = 0x204;
constexpr std::size_t kHdrContentType = 0x205;
constexpr std::size_t kHdrSize = 0x208;
constexpr std::size_t kHdrProgramId = 0x210;
constexpr std::size_t kHdrSdkVersion = 0x21C;
constexpr std::size_t kHdrFsTable = 0x240;      // 4 x 0x10
constexpr std::size_t kHdrFsHeaderHash = 0x280; // 4 x 0x20
constexpr std::size_t kHdrFsHeader = 0x400;     // 4 x 0x200

struct NcaHeader
{
	std::vector<std::uint8_t> raw = std::vector<std::uint8_t>(kNcaHeaderSize, 0);

	std::uint8_t* fsTable(int i) { return raw.data() + kHdrFsTable + 0x10 * i; }
	std::uint8_t* fsHeader(int i) { return raw.data() + kHdrFsHeader + 0x200 * i; }
	std::uint8_t* fsHeaderHash(int i) { return raw.data() + kHdrFsHeaderHash + 0x20 * i; }
	std::uint32_t mediaEnd(int i) { return get32(fsTable(i) + 4); }
};

inline void writeNcaSection(NcaHeader& h, int index, std::uint64_t start, std::uint64_t end)
{
	std::uint8_t* s = h.fsTable(index);
	put32(s + 0, (std::uint32_t)(start / 0x200));
	put32(s + 4, (std::uint32_t)(end / 0x200));
	s[8] = 0x1;
}

inline std::uint64_t sectionStart(NcaHeader& h, int index)
{
	return index == 0 ? kNcaHeaderSize : (std::uint64_t)h.mediaEnd(index - 1) * 0x200;
}

inline void writeNcaPfs0(const Crypto& c, NcaHeader& h, int index, const FileEntries& entries, std::uint32_t blockSize, Buf& buf)
{
	const auto pfs0 = buildPfs0(entries);
	const auto hashTable = hashBlocks(c, pfs0, blockSize);
	const auto masterHash = sha(c, hashTable);

	buf.write(hashTable);
	const std::uint64_t paddingSize = writePadding(buf, hashTable.size(), 0x200);

	std::uint8_t* fs = h.fsHeader(index);
	std::uint8_t* hd = fs + 8; // HierarchicalSha256Data
	put64(hd + 0x38, hashTable.size() + paddingSize); // pfs0_layer.offset
	put64(hd + 0x40, pfs0.size());                    // pfs0_layer.size

	buf.write(pfs0);
	writePadding(buf, buf.tell(), 0x200);

	writeNcaSection(h, index, sectionStart(h, index), buf.tell());

	put16(fs + 0, 2);            // version
	fs[2] = 1;                   // fs_type: PFS0
	fs[3] = 2;                   // hash_type: HierarchicalSha256
	fs[4] = 1;                   // encryption: none
	put32(hd + 0x20, blockSize); // block_size
	put32(hd + 0x24, 2);         // layer_count
	put64(hd + 0x30, hashTable.size()); // hash_layer.size
	std::memcpy(hd + 0x00, masterHash.data(), 32);
	c.sha256(h.fsHeaderHash(index), fs, 0x200);
}

inline void writeNcaRomfs(const Crypto& c, NcaHeader& h, int index, const FileEntries& entries, Buf& buf)
{
	std::uint8_t* fs = h.fsHeader(index);
	std::uint8_t* hd = fs + 8; // IntegrityMetaInfo
	std::uint8_t* levels = hd + 0x10; // 6 niveles de 0x18 bytes (empaquetados)

	std::vector<std::uint8_t> ivfc[6];
	std::uint64_t lvlSize[6] = {};
	std::uint64_t romfsSize = 0;
	ivfc[5] = buildRomfs(entries, &romfsSize);
	lvlSize[5] = romfsSize;
	for (int b = 4; b >= 0; b--)
	{
		ivfc[b] = ivfcLevel(c, ivfc[b + 1]);
		lvlSize[b] = ivfc[b].size();
	}

	std::uint64_t logical[6] = {};
	logical[0] = 0;
	for (int i = 1; i <= 5; i++)
		logical[i] = logical[i - 1] + lvlSize[i - 1];
	for (int i = 0; i < 6; i++)
	{
		std::uint8_t* l = levels + 0x18 * i;
		put64(l + 0, logical[i]);
		put64(l + 8, lvlSize[i]);
		put32(l + 0x10, 0x0E); // block size 0x4000 (log2)
		put32(l + 0x14, 0);
	}

	for (int i = 0; i < 6; i++)
		buf.write(ivfc[i]);
	writePadding(buf, buf.tell(), 0x200);

	const auto master = sha(c, ivfc[0]);
	std::memcpy(hd + 0xC0, master.data(), 32); // master_hash

	writeNcaSection(h, index, sectionStart(h, index), buf.tell());

	put16(fs + 0, 2);       // version
	fs[2] = 0;              // fs_type: RomFS
	fs[3] = 3;              // hash_type: HierarchicalIntegrity
	fs[4] = 1;              // encryption: none
	put32(hd + 0x00, 0x43465649); // "IVFC"
	put32(hd + 0x04, 0x20000);
	put32(hd + 0x08, 32);   // master_hash_size
	put32(hd + 0x0C, 7);    // max_layers
	c.sha256(h.fsHeaderHash(index), fs, 0x200);
}

inline void finishNca(const Crypto& c, NcaHeader& h, std::uint64_t titleId, std::uint8_t ncaContentType, Buf& buf)
{
	put32(h.raw.data() + kHdrMagic, 0x3341434E); // "NCA3"
	h.raw[kHdrDistribution] = 0; // System: asi no se verifica la firma
	h.raw[kHdrContentType] = ncaContentType;
	put64(h.raw.data() + kHdrSize, buf.tell());
	put64(h.raw.data() + kHdrProgramId, titleId);
	put32(h.raw.data() + kHdrSdkVersion, 0x000C1100);
	if (c.encryptHeader)
		c.encryptHeader(h.raw.data(), kNcaHeaderSize, c.user);
	buf.seek(0);
	buf.write(h.raw.data(), kNcaHeaderSize);
}

inline Nca makeNca(const Crypto& c, Buf& buf, std::uint8_t ncmType, std::uint8_t idOffset = 0)
{
	Nca n;
	n.data = buf.buf;
	n.ncmContentType = ncmType;
	n.idOffset = idOffset;
	c.sha256(n.hash, n.data.data(), n.data.size());
	return n;
}

inline Nca createProgramNca(const Crypto& c, std::uint64_t tid, const FileEntries& exefs, const FileEntries& romfs)
{
	Buf buf;
	NcaHeader h;
	buf.write(h.raw.data(), kNcaHeaderSize);
	writeNcaPfs0(c, h, 0, exefs, kPfs0ExefsBlock, buf);
	writeNcaRomfs(c, h, 1, romfs, buf);
	finishNca(c, h, tid, 0 /* Program */, buf);
	return makeNca(c, buf, kNcmProgram);
}

inline Nca createControlNca(const Crypto& c, std::uint64_t tid, const FileEntries& romfs)
{
	Buf buf;
	NcaHeader h;
	buf.write(h.raw.data(), kNcaHeaderSize);
	writeNcaRomfs(c, h, 0, romfs, buf);
	finishNca(c, h, tid, 2 /* Control */, buf);
	return makeNca(c, buf, kNcmControl);
}

inline void putContentInfo(std::uint8_t* p, const std::uint8_t* hash, std::uint64_t size, std::uint8_t type, std::uint8_t idOffset)
{
	std::memcpy(p, hash, 16); // content id
	for (int i = 0; i < 6; i++)
		p[16 + i] = (std::uint8_t)(size >> (8 * i));
	p[22] = type;
	p[23] = idOffset;
}

// NCA de metadatos (CNMT) + los datos que NCM guarda para este titulo
inline bool createMeta(const Crypto& c, std::uint64_t tid, std::vector<Nca>& ncas, Built& out)
{
	const std::size_t count = ncas.size(); // programa + control

	std::vector<std::uint8_t> cnmt(0x20 + 0x10 + count * 0x38 + 0x20, 0);
	std::uint8_t* p = cnmt.data();
	put64(p + 0x00, tid);
	put32(p + 0x08, 0);          // version
	p[0x0C] = 0x80;              // NcmContentMetaType_Application
	put16(p + 0x0E, 0x10);       // extended_header_size
	put16(p + 0x10, (std::uint16_t)count); // content_count
	put16(p + 0x12, 1);          // content_meta_count
	// 0x14 attributes = 0; 0x16 install_type = 0 (Full); 0x18 required_system_version = 0
	put64(p + 0x20, tid | 0x800); // extended header: patch_id
	for (std::size_t i = 0; i < count; i++)
	{
		std::uint8_t* e = p + 0x30 + i * 0x38;
		std::memcpy(e, ncas[i].hash, 0x20);
		putContentInfo(e + 0x20, ncas[i].hash, ncas[i].data.size(), ncas[i].ncmContentType, ncas[i].idOffset);
	}
	// los 0x20 bytes finales son el digest (en cero)

	char name[40];
	std::snprintf(name, sizeof(name), "Application_%016llX.cnmt", (unsigned long long)tid);
	FileEntries files;
	addFile(files, name, cnmt);

	Buf buf;
	NcaHeader h;
	buf.write(h.raw.data(), kNcaHeaderSize);
	writeNcaPfs0(c, h, 0, files, kPfs0MetaBlock, buf);
	finishNca(c, h, tid, 1 /* Meta */, buf);
	Nca meta = makeNca(c, buf, kNcmMeta);

	// clave del contenido: NcmContentMetaKey
	out.metaKey.assign(16, 0);
	put64(out.metaKey.data() + 0, tid);
	put32(out.metaKey.data() + 8, 0);
	out.metaKey[12] = 0x80; // Application
	out.metaKey[13] = 0;    // Full

	// datos de NCM: cabecera (8) + cabecera extendida (16) + 0x18 por contenido (meta primero)
	const std::size_t total = count + 1;
	out.metaDbData.assign(8 + 16 + total * 0x18, 0);
	std::uint8_t* d = out.metaDbData.data();
	put16(d + 0, 0x10);                  // extended_header_size
	put16(d + 2, (std::uint16_t)total);  // content_count (incluye el meta)
	put16(d + 4, 1);                     // content_meta_count
	d[6] = 0;                            // attributes
	d[7] = 0;                            // storage_id
	put64(d + 8, tid | 0x800);           // extended: patch_id (required versions en cero)
	putContentInfo(d + 24, meta.hash, meta.data.size(), kNcmMeta, 0);
	for (std::size_t i = 0; i < count; i++)
		putContentInfo(d + 24 + (i + 1) * 0x18, ncas[i].hash, ncas[i].data.size(), ncas[i].ncmContentType, ncas[i].idOffset);

	ncas.push_back(std::move(meta));
	return true;
}

} // namespace detail

// ---------- API ---------------------------------------------------------------

inline bool build(const Params& p, const Crypto& crypto, Built& out, std::string& err)
{
	using namespace detail;
	if (!crypto.sha256)
	{
		err = "falta la funcion SHA-256";
		return false;
	}
	if (p.nroPath.empty())
	{
		err = "falta la ruta del NRO (campo binary)";
		return false;
	}
	if (p.cores != 3 && p.cores != 4)
	{
		err = "los nucleos deben ser 3 o 4";
		return false;
	}
	if (p.addressSpace != kBit32 && p.addressSpace != kBit36 && p.addressSpace != kBit39)
	{
		err = "los bits deben ser 32, 36 o 39";
		return false;
	}
	if (!p.mainData || !p.mainSize || !p.npdmData || !p.npdmSize)
	{
		err = "falta la plantilla del forwarder";
		return false;
	}

	out = Built();
	out.titleId = p.titleId;

	// --- programa ---
	std::vector<std::uint8_t> npdm(p.npdmData, p.npdmData + p.npdmSize);
	if (!patchNpdm(npdm, p.titleId, p.addressSpace, p.cores, p.svcDebug, err))
		return false;

	FileEntries exefs;
	addFile(exefs, "main", p.mainData, p.mainSize);
	addFile(exefs, "main.npdm", npdm);

	// una ruta con espacios va entre comillas en argv para que cuente como un solo argumento
	const std::string argv = p.nroPath.find(' ') == std::string::npos ? p.nroPath : "\"" + p.nroPath + "\"";
	FileEntries romfs;
	addFile(romfs, "/nextArgv", argv);
	addFile(romfs, "/nextNroPath", p.nroPath);

	out.ncas.push_back(createProgramNca(crypto, p.titleId, exefs, romfs));

	// --- control ---
	std::vector<std::uint8_t> nacp;
	if (!makeNacp(nacp, p, err))
		return false;
	FileEntries control;
	addFile(control, "/control.nacp", nacp);
	if (!p.icon.empty())
		addFile(control, "/icon_AmericanEnglish.dat", p.icon);
	out.ncas.push_back(createControlNca(crypto, p.titleId, control));

	// --- metadatos (el meta queda al final) ---
	return createMeta(crypto, p.titleId, out.ncas, out);
}

// ---------- title id ------------------------------------------------------------

// Title ID generado: prefijo 05 + hash de la ruta (igual que forwarder_id() de Sphaira: SHA-256 de
// ruta + argv, donde argv es la propia ruta; primeros 8 bytes en little-endian, enmascarados).
inline std::uint64_t generatedTitleId(const Crypto& c, const std::string& nroPath)
{
	const std::string data = nroPath + nroPath;
	std::uint8_t hash[32];
	c.sha256(hash, data.data(), data.size());
	std::uint64_t v;
	std::memcpy(&v, hash, 8);
	return 0x0500000000000000ull | (v & 0x00FFFFFFFFFFF000ull);
}

// Valida un Title ID escrito a mano (16 digitos hexadecimales, con o sin 0x). false = no valido.
inline bool parseTitleId(const std::string& text, std::uint64_t& out)
{
	std::size_t i = 0;
	if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
		i = 2;
	if (text.size() - i != 16)
		return false;
	std::uint64_t v = 0;
	for (; i < text.size(); i++)
	{
		const char ch = text[i];
		int d;
		if (ch >= '0' && ch <= '9') d = ch - '0';
		else if (ch >= 'a' && ch <= 'f') d = ch - 'a' + 10;
		else if (ch >= 'A' && ch <= 'F') d = ch - 'A' + 10;
		else return false;
		v = (v << 4) | (std::uint64_t)d;
	}
	// por debajo estan los modulos y aplicaciones del sistema; por encima de 0x0F... no hay aplicaciones
	if (v < 0x0100000000010000ull || v > 0x0FFFFFFFFFFFFFFFull)
		return false;
	out = v;
	return true;
}

// ---------- icono ---------------------------------------------------------------

// Deja el JPEG listo para icon_AmericanEnglish.dat: debe ser base (SOF0), 256x256 y pesar menos de
// 0x20000 bytes. Se quitan los bloques de metadatos (EXIF, ICC, comentarios...) porque el menu de
// inicio muestra un "?" si el icono los trae (misma regla que nspfwd). Devuelve false con el motivo.
inline bool prepareIcon(const std::vector<std::uint8_t>& in, std::vector<std::uint8_t>& out, std::string& why)
{
	out.clear();
	if (in.size() < 4 || in[0] != 0xFF || in[1] != 0xD8)
	{
		why = "no es un JPEG";
		return false;
	}
	std::vector<std::uint8_t> res = {0xFF, 0xD8};
	std::size_t pos = 2;
	bool haveSof = false;
	while (pos + 4 <= in.size())
	{
		if (in[pos] != 0xFF)
		{
			why = "JPEG danado";
			return false;
		}
		const std::uint8_t marker = in[pos + 1];
		if (marker == 0xFF) // relleno
		{
			pos++;
			continue;
		}
		if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01)
		{
			res.push_back(0xFF);
			res.push_back(marker);
			pos += 2;
			continue;
		}
		const std::size_t len = ((std::size_t)in[pos + 2] << 8) | in[pos + 3];
		if (len < 2 || pos + 2 + len > in.size())
		{
			why = "JPEG danado";
			return false;
		}
		if (marker == 0xC2 || marker == 0xC1 || marker == 0xC3 || (marker >= 0xC5 && marker <= 0xCF && marker != 0xC8 && marker != 0xCC))
		{
			why = "el JPEG no es de tipo base (no progresivo)";
			return false;
		}
		if (marker == 0xC0)
		{
			if (len < 8)
			{
				why = "JPEG danado";
				return false;
			}
			const unsigned h = ((unsigned)in[pos + 5] << 8) | in[pos + 6];
			const unsigned w = ((unsigned)in[pos + 7] << 8) | in[pos + 8];
			if (w != 256 || h != 256)
			{
				why = "el icono debe ser de 256x256 (el actual es " + std::to_string(w) + "x" + std::to_string(h) + ")";
				return false;
			}
			haveSof = true;
		}
		const bool dropMeta = (marker >= 0xE1 && marker <= 0xEF) || marker == 0xFE; // APP1..APP15 y comentarios
		if (marker == 0xDA) // inicio del scan: lo que sigue (datos + EOI) se copia tal cual
		{
			res.insert(res.end(), in.begin() + (long)pos, in.end());
			if (!haveSof)
			{
				why = "JPEG sin cabecera de imagen";
				return false;
			}
			if (res.size() >= 0x20000)
			{
				why = "el icono pesa demasiado (maximo 128 KB)";
				return false;
			}
			out = std::move(res);
			return true;
		}
		if (!dropMeta)
			res.insert(res.end(), in.begin() + (long)pos, in.begin() + (long)(pos + 2 + len));
		pos += 2 + len;
	}
	why = "JPEG incompleto";
	return false;
}

} // namespace fwdbuild
