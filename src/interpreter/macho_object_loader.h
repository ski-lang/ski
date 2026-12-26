#ifndef SKI_INTERPRETER_MACHO_OBJECT_LOADER_H
#define SKI_INTERPRETER_MACHO_OBJECT_LOADER_H

#if defined(__APPLE__)

#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#ifndef MAP_JIT
#define MAP_JIT 0x800
#endif
#endif

#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif

#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ski {
namespace aot {
namespace macho_detail {

constexpr std::uint32_t kMachMagic64 = 0xfeedfacfu;
constexpr std::uint32_t kMachFileTypeObject = 1u;
constexpr std::uint32_t kCpuTypeX86_64 = 0x01000007u;
constexpr std::uint32_t kCpuTypeArm64 = 0x0100000cu;
constexpr std::uint32_t kLoadCommandSymtab = 0x2u;
constexpr std::uint32_t kLoadCommandSegment64 = 0x19u;
constexpr std::uint32_t kSectionTypeMask = 0xffu;
constexpr std::uint32_t kSectionZerofill = 0x1u;
constexpr std::uint32_t kSectionGbZerofill = 0xcu;
constexpr std::uint32_t kSectionThreadLocalZerofill = 0x12u;
constexpr std::uint8_t kSymbolStab = 0xe0u;
constexpr std::uint8_t kSymbolTypeMask = 0x0eu;
constexpr std::uint8_t kSymbolExternal = 0x01u;
constexpr std::uint8_t kSymbolTypeUndefined = 0x0u;
constexpr std::uint8_t kSymbolTypeAbsolute = 0x2u;
constexpr std::uint8_t kSymbolTypeSection = 0x0eu;
constexpr std::uint16_t kSymbolWeakReference = 0x0040u;

struct macho_header_64 {
    std::uint32_t magic;
    std::uint32_t cputype;
    std::uint32_t cpusubtype;
    std::uint32_t filetype;
    std::uint32_t ncmds;
    std::uint32_t sizeofcmds;
    std::uint32_t flags;
    std::uint32_t reserved;
};

struct macho_load_command {
    std::uint32_t cmd;
    std::uint32_t cmdsize;
};

struct macho_segment_command_64 {
    std::uint32_t cmd;
    std::uint32_t cmdsize;
    char segname[16];
    std::uint64_t vmaddr;
    std::uint64_t vmsize;
    std::uint64_t fileoff;
    std::uint64_t filesize;
    std::uint32_t maxprot;
    std::uint32_t initprot;
    std::uint32_t nsects;
    std::uint32_t flags;
};

struct macho_section_64 {
    char sectname[16];
    char segname[16];
    std::uint64_t addr;
    std::uint64_t size;
    std::uint32_t offset;
    std::uint32_t align;
    std::uint32_t reloff;
    std::uint32_t nreloc;
    std::uint32_t flags;
    std::uint32_t reserved1;
    std::uint32_t reserved2;
    std::uint32_t reserved3;
};

struct macho_symtab_command {
    std::uint32_t cmd;
    std::uint32_t cmdsize;
    std::uint32_t symoff;
    std::uint32_t nsyms;
    std::uint32_t stroff;
    std::uint32_t strsize;
};

struct macho_nlist_64 {
    std::uint32_t n_strx;
    std::uint8_t n_type;
    std::uint8_t n_sect;
    std::uint16_t n_desc;
    std::uint64_t n_value;
};

struct macho_relocation_info {
    std::uint32_t r_address;
    std::uint32_t r_info;
};

static_assert(sizeof(macho_header_64) == 32, "Mach-O header layout");
static_assert(sizeof(macho_segment_command_64) == 72,
              "Mach-O segment layout");
static_assert(sizeof(macho_section_64) == 80, "Mach-O section layout");
static_assert(sizeof(macho_nlist_64) == 16, "Mach-O symbol layout");
static_assert(sizeof(macho_relocation_info) == 8,
              "Mach-O relocation layout");

struct macho_loaded_object {
    void *mapping = nullptr;
    std::size_t mapping_size = 0;
    std::unordered_map<std::string, void *> symbols;
};

inline bool macho_range_ok(std::size_t total, std::uint64_t offset,
                           std::uint64_t size) {
    return offset <= total && size <= total - offset;
}

inline std::int64_t macho_sign_extend(std::uint64_t value, unsigned bits) {
    const std::uint64_t sign = std::uint64_t{1} << (bits - 1);
    return static_cast<std::int64_t>((value ^ sign) - sign);
}

inline bool is_macho_relocatable(const std::string &bytes) {
    if (bytes.size() < sizeof(macho_header_64))
        return false;
    macho_header_64 header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    return header.magic == kMachMagic64 &&
           header.filetype == kMachFileTypeObject;
}

inline void *map_macho_memory(std::size_t size, std::string &error) {
#if defined(__APPLE__) && defined(__aarch64__)
    void *mapping =
        mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
#else
    void *mapping = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    if (mapping == MAP_FAILED) {
        error = std::string("cannot map native provider object: ") +
                std::strerror(errno);
        return nullptr;
    }
#if defined(__APPLE__) && defined(__aarch64__)
    pthread_jit_write_protect_np(0);
#endif
    return mapping;
}

inline void finish_macho_memory(void *mapping, std::size_t size) {
#if defined(__APPLE__)
#if defined(__aarch64__)
    pthread_jit_write_protect_np(1);
#endif
    sys_icache_invalidate(mapping, size);
#else
    (void)mapping;
    (void)size;
#endif
}

inline void drop_macho_memory(void *mapping, std::size_t size) {
    if (!mapping)
        return;
#if defined(__APPLE__) && defined(__aarch64__)
    pthread_jit_write_protect_np(1);
#endif
    munmap(mapping, size);
}

inline bool macho_relocation_width(std::uint32_t length,
                                   std::size_t &width) {
    switch (length) {
        case 0: width = 1; return true;
        case 1: width = 2; return true;
        case 2: width = 4; return true;
        case 3: width = 8; return true;
        default: return false;
    }
}

inline bool load_macho_relocatable(const std::string &bytes,
                                   macho_loaded_object &out,
                                   std::string &error) {
    out = macho_loaded_object{};
    error.clear();

    void *mapping = nullptr;
    std::size_t mapping_size = 0;
    auto fail = [&](const std::string &message) -> bool {
        if (mapping)
            drop_macho_memory(mapping, mapping_size);
        mapping = nullptr;
        error = message;
        return false;
    };

    if (bytes.size() < sizeof(macho_header_64))
        return fail("native provider object is truncated");
    macho_header_64 header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (header.magic != kMachMagic64 ||
        header.filetype != kMachFileTypeObject) {
        return fail("native provider object is not a 64-bit Mach-O relocatable");
    }
#if defined(__aarch64__)
    if (header.cputype != kCpuTypeArm64)
        return fail("native provider object has mismatched ARM64 architecture");
#elif defined(__x86_64__)
    if (header.cputype != kCpuTypeX86_64)
        return fail("native provider object has mismatched x86_64 architecture");
#else
    return fail("native provider object has unsupported architecture");
#endif
    if (header.ncmds > 100000u ||
        !macho_range_ok(bytes.size(), sizeof(header), header.sizeofcmds)) {
        return fail("native provider object has an invalid load command area");
    }

    std::vector<macho_section_64> sections;
    macho_symtab_command symtab{};
    bool have_symtab = false;
    std::size_t command_offset = sizeof(header);
    const std::size_t command_end =
        sizeof(header) + static_cast<std::size_t>(header.sizeofcmds);
    for (std::uint32_t i = 0; i < header.ncmds; ++i) {
        if (!macho_range_ok(bytes.size(), command_offset,
                            sizeof(macho_load_command))) {
            return fail("native provider object has a truncated load command");
        }
        macho_load_command command{};
        std::memcpy(&command, bytes.data() + command_offset,
                    sizeof(command));
        if (command.cmdsize < sizeof(command) ||
            !macho_range_ok(bytes.size(), command_offset, command.cmdsize) ||
            command_offset + command.cmdsize > command_end) {
            return fail("native provider object has an invalid load command");
        }
        if (command.cmd == kLoadCommandSegment64) {
            if (command.cmdsize < sizeof(macho_segment_command_64))
                return fail("native provider object has an invalid segment");
            macho_segment_command_64 segment{};
            std::memcpy(&segment, bytes.data() + command_offset,
                        sizeof(segment));
            if (segment.nsects > 100000u ||
                segment.nsects >
                    (command.cmdsize - sizeof(segment)) /
                        sizeof(macho_section_64)) {
                return fail(
                    "native provider object has an invalid section table");
            }
            for (std::uint32_t j = 0; j < segment.nsects; ++j) {
                macho_section_64 section{};
                std::memcpy(&section,
                            bytes.data() + command_offset + sizeof(segment) +
                                static_cast<std::size_t>(j) *
                                    sizeof(macho_section_64),
                            sizeof(section));
                sections.push_back(section);
                if (sections.size() > 100000u)
                    return fail(
                        "native provider object has too many sections");
            }
        } else if (command.cmd == kLoadCommandSymtab) {
            if (command.cmdsize < sizeof(macho_symtab_command))
                return fail("native provider object has an invalid symbol table");
            if (have_symtab)
                return fail(
                    "native provider object has duplicate symbol tables");
            std::memcpy(&symtab, bytes.data() + command_offset,
                        sizeof(symtab));
            have_symtab = true;
        }
        command_offset += command.cmdsize;
    }
    if (command_offset != command_end)
        return fail("native provider object has a mis-sized load command area");
    if (sections.empty())
        return fail("native provider object has no sections");
    if (!have_symtab)
        return fail("native provider object has no symbol table");

    if (symtab.nsyms > 10000000u ||
        !macho_range_ok(bytes.size(), symtab.symoff,
                        static_cast<std::uint64_t>(symtab.nsyms) *
                            sizeof(macho_nlist_64)) ||
        symtab.strsize == 0 ||
        !macho_range_ok(bytes.size(), symtab.stroff, symtab.strsize)) {
        return fail("native provider object has an invalid symbol table");
    }

    std::uint64_t max_address = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> occupied;
    for (const macho_section_64 &section : sections) {
        if (section.addr > std::numeric_limits<std::uint64_t>::max() -
                               section.size) {
            return fail("native provider object section is too large");
        }
        const std::uint64_t end = section.addr + section.size;
        if (end > 256ull * 1024ull * 1024ull)
            return fail("native provider object is too large");
        max_address = std::max(max_address, end);
        if (section.size == 0)
            continue;
        const std::uint32_t type = section.flags & kSectionTypeMask;
        const bool zerofill = type == kSectionZerofill ||
                              type == kSectionGbZerofill ||
                              type == kSectionThreadLocalZerofill;
        if (!zerofill &&
            !macho_range_ok(bytes.size(), section.offset, section.size)) {
            return fail("native provider object section is truncated");
        }
        for (const auto &other : occupied) {
            if (section.addr < other.second && other.first < end)
                return fail(
                    "native provider object has overlapping sections");
        }
        occupied.emplace_back(section.addr, end);
    }
    if (max_address == 0)
        return fail("native provider object has no allocated sections");
    if (max_address > std::numeric_limits<std::size_t>::max())
        return fail("native provider object is too large");
    mapping_size = static_cast<std::size_t>(max_address);
    mapping = map_macho_memory(mapping_size, error);
    if (!mapping)
        return false;

    for (const macho_section_64 &section : sections) {
        if (section.size == 0)
            continue;
        unsigned char *destination =
            static_cast<unsigned char *>(mapping) +
            static_cast<std::size_t>(section.addr);
        const std::uint32_t type = section.flags & kSectionTypeMask;
        const bool zerofill = type == kSectionZerofill ||
                              type == kSectionGbZerofill ||
                              type == kSectionThreadLocalZerofill;
        if (zerofill) {
            std::memset(destination, 0,
                        static_cast<std::size_t>(section.size));
        } else {
            std::memcpy(destination, bytes.data() + section.offset,
                        static_cast<std::size_t>(section.size));
        }
    }

    auto symbol_name = [&](std::uint32_t index, std::string &name) -> bool {
        name.clear();
        if (index == 0)
            return true;
        if (index >= symtab.strsize)
            return false;
        const char *begin = bytes.data() + symtab.stroff + index;
        const std::size_t available =
            static_cast<std::size_t>(symtab.strsize) - index;
        if (std::memchr(begin, '\0', available) == nullptr)
            return false;
        name.assign(begin);
        return true;
    };

    std::unordered_map<std::string, void *> exported;
    std::vector<std::uintptr_t> symbol_address(symtab.nsyms, 0);
    auto export_symbol = [&](const std::string &name,
                             std::uintptr_t address) {
        if (name.empty() || address == 0)
            return;
        exported[name] = reinterpret_cast<void *>(address);
        if (name[0] == '_' && name.size() > 1)
            exported[name.substr(1)] = reinterpret_cast<void *>(address);
    };
    for (std::uint32_t i = 0; i < symtab.nsyms; ++i) {
        macho_nlist_64 symbol{};
        std::memcpy(&symbol,
                    bytes.data() + symtab.symoff +
                        static_cast<std::size_t>(i) * sizeof(symbol),
                    sizeof(symbol));
        if ((symbol.n_type & kSymbolStab) != 0)
            continue;
        std::string name;
        if (!symbol_name(symbol.n_strx, name))
            return fail("native provider object has an invalid symbol name");
        const std::uint8_t type = symbol.n_type & kSymbolTypeMask;
        const bool external = (symbol.n_type & kSymbolExternal) != 0;
        std::uintptr_t address = 0;
        if (type == kSymbolTypeSection) {
            if (symbol.n_sect == 0 || symbol.n_sect > sections.size())
                return fail(
                    "native provider object has an invalid symbol section");
            const macho_section_64 &section =
                sections[static_cast<std::size_t>(symbol.n_sect - 1)];
            if (symbol.n_value < section.addr ||
                symbol.n_value > section.addr + section.size) {
                return fail(
                    "native provider object has an out-of-range symbol");
            }
            address = reinterpret_cast<std::uintptr_t>(mapping) +
                      static_cast<std::uintptr_t>(symbol.n_value);
            if (external)
                export_symbol(name, address);
        } else if (type == kSymbolTypeAbsolute) {
            address = static_cast<std::uintptr_t>(symbol.n_value);
            if (external)
                export_symbol(name, address);
        } else if (type == kSymbolTypeUndefined) {
            if (symbol.n_value != 0)
                return fail(
                    "native provider object uses common symbols");
            if (external && !name.empty()) {
                std::string lookup_name = name;
                if (lookup_name[0] == '_' && lookup_name.size() > 1)
                    lookup_name.erase(lookup_name.begin());
                void *resolved = dlsym(RTLD_DEFAULT, lookup_name.c_str());
                if (!resolved &&
                    (symbol.n_desc & kSymbolWeakReference) == 0) {
                    return fail(
                        "native provider object references undefined symbol " +
                        name);
                }
                address = reinterpret_cast<std::uintptr_t>(resolved);
            }
        } else {
            return fail("native provider object has an unsupported symbol type");
        }
        symbol_address[i] = address;
    }

    auto resolve_target = [&](std::uint32_t symbol_number, bool external,
                              std::uintptr_t &address) -> bool {
        if (external) {
            if (symbol_number >= symbol_address.size())
                return false;
            address = symbol_address[symbol_number];
            return true;
        }
        if (symbol_number == 0) {
            address = 0;
            return true;
        }
        if (symbol_number > sections.size())
            return false;
        address = reinterpret_cast<std::uintptr_t>(mapping) +
                  static_cast<std::uintptr_t>(
                      sections[symbol_number - 1].addr);
        return true;
    };

    const bool arm64 = header.cputype == kCpuTypeArm64;
    for (const macho_section_64 &section : sections) {
        if (section.nreloc == 0)
            continue;
        if (section.nreloc > 10000000u ||
            !macho_range_ok(bytes.size(), section.reloff,
                            static_cast<std::uint64_t>(section.nreloc) *
                                sizeof(macho_relocation_info))) {
            return fail("native provider object has an invalid relocation table");
        }
        bool have_subtractor = false;
        std::uint32_t subtractor_offset = 0;
        std::uintptr_t subtractor_address = 0;
        bool have_pending_addend = false;
        std::int64_t pending_addend = 0;
        for (std::uint32_t i = 0; i < section.nreloc; ++i) {
            macho_relocation_info relocation{};
            std::memcpy(&relocation,
                        bytes.data() + section.reloff +
                            static_cast<std::size_t>(i) * sizeof(relocation),
                        sizeof(relocation));
            if ((relocation.r_address & 0x80000000u) != 0)
                return fail(
                    "native provider object uses scattered relocations");
            const std::uint32_t offset = relocation.r_address;
            const std::uint32_t info = relocation.r_info;
            const std::uint32_t symbol_number = info & 0x00ffffffu;
            const bool pcrel = ((info >> 24) & 1u) != 0;
            const std::uint32_t length = (info >> 25) & 3u;
            const bool external = ((info >> 27) & 1u) != 0;
            const std::uint32_t type = (info >> 28) & 0x0fu;
            std::size_t width = 0;
            if (!macho_relocation_width(length, width))
                return fail(
                    "native provider object has an invalid relocation width");
            if (offset > section.size ||
                width > static_cast<std::size_t>(section.size - offset)) {
                return fail(
                    "native provider object relocation is out of range");
            }
            unsigned char *place =
                static_cast<unsigned char *>(mapping) +
                static_cast<std::size_t>(section.addr) + offset;
            const std::uintptr_t place_address =
                reinterpret_cast<std::uintptr_t>(place);

            if (arm64) {
                if (type == 10u) {
                    if (external || pcrel)
                        return fail(
                            "native provider object has an invalid ARM64 "
                            "addend relocation");
                    pending_addend =
                        macho_sign_extend(symbol_number, 24);
                    have_pending_addend = true;
                    continue;
                }
                bool had_explicit_addend = false;
                std::int64_t explicit_addend = 0;
                if (have_pending_addend) {
                    had_explicit_addend = true;
                    explicit_addend = pending_addend;
                    have_pending_addend = false;
                }
                if (type == 1u) {
                    if (had_explicit_addend)
                        return fail(
                            "native provider object has an invalid ARM64 "
                            "addend pair");
                    if (have_subtractor)
                        return fail(
                            "native provider object has an invalid ARM64 "
                            "subtractor pair");
                    std::uintptr_t symbol = 0;
                    if (!resolve_target(symbol_number, external, symbol))
                        return fail(
                            "native provider object has an invalid relocation "
                            "symbol");
                    have_subtractor = true;
                    subtractor_offset = offset;
                    subtractor_address = symbol;
                    continue;
                }
                if (type == 0u) {
                    if (width != 8)
                        return fail(
                            "native provider object has an invalid ARM64 "
                            "unsigned relocation");
                    if (had_explicit_addend)
                        return fail(
                            "native provider object has an invalid ARM64 "
                            "addend pair");
                    std::int64_t addend = 0;
                    std::memcpy(&addend, place, sizeof(addend));
                    std::uint64_t value = 0;
                    if (have_subtractor) {
                        if (offset != subtractor_offset)
                            return fail(
                                "native provider object has an invalid ARM64 "
                                "subtractor pair");
                        std::uintptr_t symbol = 0;
                        if (!resolve_target(symbol_number, external, symbol))
                            return fail(
                                "native provider object has an invalid "
                                "relocation symbol");
                        const std::uint64_t difference =
                            static_cast<std::uint64_t>(symbol) -
                            static_cast<std::uint64_t>(subtractor_address);
                        value = difference +
                                static_cast<std::uint64_t>(addend);
                        have_subtractor = false;
                    } else if (external) {
                        std::uintptr_t symbol = 0;
                        if (!resolve_target(symbol_number, external, symbol))
                            return fail(
                                "native provider object has an invalid "
                                "relocation symbol");
                        value = static_cast<std::uint64_t>(symbol) +
                                static_cast<std::uint64_t>(addend);
                    } else {
                        /* A local section relocation stores the old virtual
                         * address in-place; the image is mapped at its original
                         * relative layout, so only the mapping base is added. */
                        if (addend < 0)
                            return fail(
                                "native provider object has an invalid local "
                                "relocation address");
                        value = reinterpret_cast<std::uintptr_t>(mapping) +
                                static_cast<std::uint64_t>(addend);
                    }
                    std::memcpy(place, &value, sizeof(value));
                    continue;
                }
                if (have_subtractor)
                    return fail(
                        "native provider object has an invalid ARM64 "
                        "subtractor pair");
                if (type == 2u) {
                    if (width != 4 || !pcrel)
                        return fail(
                            "native provider object has an invalid ARM64 "
                            "branch relocation");
                    std::uint32_t instruction = 0;
                    std::memcpy(&instruction, place, sizeof(instruction));
                    if ((instruction & 0x7c000000u) != 0x14000000u)
                        return fail(
                            "native provider object has an invalid ARM64 "
                            "branch instruction");
                    const std::int64_t branch_addend = macho_sign_extend(
                        static_cast<std::uint64_t>(
                            instruction & 0x03ffffffu)
                            << 2,
                        28);
                    std::uintptr_t symbol = 0;
                    if (!resolve_target(symbol_number, external, symbol))
                        return fail(
                            "native provider object has an invalid relocation "
                            "symbol");
                    const std::int64_t target =
                        static_cast<std::int64_t>(symbol) + branch_addend +
                        explicit_addend;
                    const std::int64_t delta =
                        target - static_cast<std::int64_t>(place_address);
                    if ((delta & 3) != 0 || delta < -(1ll << 27) ||
                        delta > (1ll << 27) - 4) {
                        return fail(
                            "native provider object branch is out of range");
                    }
                    const std::uint32_t immediate =
                        static_cast<std::uint32_t>(delta >> 2) & 0x03ffffffu;
                    instruction =
                        (instruction & ~0x03ffffffu) | immediate;
                    std::memcpy(place, &instruction, sizeof(instruction));
                    continue;
                }
                if (type == 3u) {
                    if (width != 4 || !pcrel)
                        return fail(
                            "native provider object has an invalid ARM64 page "
                            "relocation");
                    std::uint32_t instruction = 0;
                    std::memcpy(&instruction, place, sizeof(instruction));
                    if ((instruction & 0x9f000000u) != 0x90000000u)
                        return fail(
                            "native provider object has an invalid ARM64 page "
                            "instruction");
                    std::uintptr_t symbol = 0;
                    if (!resolve_target(symbol_number, external, symbol))
                        return fail(
                            "native provider object has an invalid relocation "
                            "symbol");
                    const std::uint64_t target =
                        static_cast<std::uint64_t>(
                            static_cast<std::int64_t>(symbol) +
                            explicit_addend);
                    const std::uint64_t target_page = target & ~0xfffull;
                    const std::uint64_t place_page =
                        static_cast<std::uint64_t>(place_address) & ~0xfffull;
                    const std::int64_t page_delta =
                        (static_cast<std::int64_t>(target_page) -
                         static_cast<std::int64_t>(place_page)) /
                        4096;
                    if (page_delta < -(1ll << 20) ||
                        page_delta > (1ll << 20) - 1) {
                        return fail(
                            "native provider object page relocation is out of "
                            "range");
                    }
                    const std::uint32_t immediate =
                        static_cast<std::uint32_t>(page_delta) & 0x1fffffu;
                    instruction =
                        (instruction & ~0x60ffffe0u) |
                        (((immediate & 3u) << 29) |
                         (((immediate >> 2) & 0x7ffffu) << 5));
                    std::memcpy(place, &instruction, sizeof(instruction));
                    continue;
                }
                if (type == 4u) {
                    if (width != 4 || pcrel)
                        return fail(
                            "native provider object has an invalid ARM64 page "
                            "offset relocation");
                    std::uintptr_t symbol = 0;
                    if (!resolve_target(symbol_number, external, symbol))
                        return fail(
                            "native provider object has an invalid relocation "
                            "symbol");
                    const std::uint32_t low =
                        static_cast<std::uint32_t>(
                            static_cast<std::uint64_t>(
                                static_cast<std::int64_t>(symbol) +
                                explicit_addend) &
                            0xfffu);
                    std::uint32_t instruction = 0;
                    std::memcpy(&instruction, place, sizeof(instruction));
                    if ((instruction & 0x1f000000u) == 0x11000000u) {
                        if ((instruction & 0x00400000u) != 0)
                            return fail(
                                "native provider object has an unsupported "
                                "ARM64 shifted page offset instruction");
                        instruction =
                            (instruction & ~(0xfffu << 10)) | (low << 10);
                    } else if ((instruction & 0x3b000000u) == 0x39000000u) {
                        const std::uint32_t scale =
                            1u << ((instruction >> 30) & 3u);
                        if (low % scale != 0)
                            return fail(
                                "native provider object has an unaligned ARM64 "
                                "page offset relocation");
                        const std::uint32_t immediate = low / scale;
                        instruction = (instruction & ~(0xfffu << 10)) |
                                      (immediate << 10);
                    } else {
                        return fail(
                            "native provider object has an unsupported ARM64 "
                            "page offset instruction");
                    }
                    std::memcpy(place, &instruction, sizeof(instruction));
                    continue;
                }
                return fail(
                    "native provider object has unsupported ARM64 "
                    "relocation type " +
                    std::to_string(type));
            }

            if (have_pending_addend)
                return fail(
                    "native provider object has an unexpected addend "
                    "relocation");
            if (type == 5u) {
                if (have_subtractor)
                    return fail(
                        "native provider object has an invalid x86_64 "
                        "subtractor pair");
                std::uintptr_t symbol = 0;
                if (!resolve_target(symbol_number, external, symbol))
                    return fail(
                        "native provider object has an invalid relocation "
                        "symbol");
                have_subtractor = true;
                subtractor_offset = offset;
                subtractor_address = symbol;
                continue;
            }
            if (type == 0u) {
                if (width != 8)
                    return fail(
                        "native provider object has an invalid x86_64 unsigned "
                        "relocation");
                std::int64_t addend = 0;
                std::memcpy(&addend, place, sizeof(addend));
                std::uint64_t value = 0;
                if (have_subtractor) {
                    if (offset != subtractor_offset)
                        return fail(
                            "native provider object has an invalid x86_64 "
                            "subtractor pair");
                    std::uintptr_t symbol = 0;
                    if (!resolve_target(symbol_number, external, symbol))
                        return fail(
                            "native provider object has an invalid relocation "
                            "symbol");
                    value = static_cast<std::uint64_t>(symbol) -
                            static_cast<std::uint64_t>(subtractor_address) +
                            static_cast<std::uint64_t>(addend);
                    have_subtractor = false;
                } else if (external) {
                    std::uintptr_t symbol = 0;
                    if (!resolve_target(symbol_number, external, symbol))
                        return fail(
                            "native provider object has an invalid relocation "
                            "symbol");
                    value = static_cast<std::uint64_t>(symbol) +
                            static_cast<std::uint64_t>(addend);
                } else {
                    /* A local section relocation stores the old virtual
                     * address in-place; the object is mapped at its original
                     * relative layout, so only the mapping base is added. */
                    if (addend < 0)
                        return fail(
                            "native provider object has an invalid local "
                            "relocation address");
                    value = reinterpret_cast<std::uintptr_t>(mapping) +
                            static_cast<std::uint64_t>(addend);
                }
                std::memcpy(place, &value, sizeof(value));
                continue;
            }
            if (have_subtractor)
                return fail(
                    "native provider object has an invalid x86_64 subtractor "
                    "pair");
            if (type == 1u || type == 2u) {
                if (width != 4 || !pcrel)
                    return fail(
                        "native provider object has an invalid x86_64 pc "
                        "relative relocation");
                if (!external) {
                    /* Local section relocations already carry the object
                     * layout's pc-relative displacement; mapping preserves
                     * that layout. */
                    continue;
                }
                std::int32_t addend = 0;
                std::memcpy(&addend, place, sizeof(addend));
                std::uintptr_t symbol = 0;
                if (!resolve_target(symbol_number, external, symbol))
                    return fail(
                        "native provider object has an invalid relocation "
                        "symbol");
                const std::int64_t target =
                    static_cast<std::int64_t>(symbol) + addend;
                const std::int64_t delta =
                    target -
                    (static_cast<std::int64_t>(place_address) + 4);
                if (delta < std::numeric_limits<std::int32_t>::min() ||
                    delta > std::numeric_limits<std::int32_t>::max()) {
                    return fail(
                        "native provider object pc relative relocation is out "
                        "of range");
                }
                const std::int32_t value = static_cast<std::int32_t>(delta);
                std::memcpy(place, &value, sizeof(value));
                continue;
            }
            return fail(
                "native provider object has unsupported x86_64 relocation type " +
                std::to_string(type));
        }
        if (have_subtractor)
            return fail(
                "native provider object has an incomplete subtractor pair");
        if (have_pending_addend)
            return fail(
                "native provider object has an incomplete addend relocation");
    }

    finish_macho_memory(mapping, mapping_size);
    out.mapping = mapping;
    out.mapping_size = mapping_size;
    out.symbols = std::move(exported);
    return true;
}

} // namespace macho_detail
} // namespace aot
} // namespace ski

#endif

#endif
