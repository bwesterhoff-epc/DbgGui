// MIT License
//
// Copyright (c) 2022 vvainola
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

// The fts fuzzy-match implementation is compiled here for the Linux build
#define FTS_FUZZY_MATCH_IMPLEMENTATION
#include "fts_fuzzy_match.h"

#include "dbghelp_symbols_lookup.h"
#include "raw_symbol.h"
#include "variant_symbol.h"

#include <elfutils/libdw.h>
#include <elfutils/libdwfl.h>
#include <dwarf.h>
#include <unistd.h>

#include <cxxabi.h>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// A single loaded object (executable or shared library) whose DWARF is being read
struct DwarfModule {
    std::string name;       // module name; used for "module|symbol" prefixing
    Dwarf*      dwarf;      // libdw handle for this module
    Dwarf_Addr  load_bias;  // runtime_addr = link_time_addr + load_bias
    bool        is_current; // whether this is the module DbgGui itself runs in
};

// Kept alive for the process lifetime so pointer targets can be named from arbitrary addresses via
// libdwfl after loading (see symbolNameForAddress). Reading symbol values does not need it.
Dwfl* g_dwfl = nullptr;

// Forward declarations for the mutually-recursive type builders below
std::unique_ptr<RawSymbol> buildType(Dwarf_Die* type);
bool resolveType(Dwarf_Die* die, Dwarf_Die* out);

std::unique_ptr<RawSymbol> buildPointer(Dwarf_Die* type) {

    // Get pointer width
    Dwarf_Word size = sizeof(void*);
    dwarf_aggregate_size(type, &size);

    auto raw        = std::make_unique<RawSymbol>();
    raw->tag        = SymTagPointerType;
    raw->info.Size  = static_cast<uint32_t>(size);

    return raw;
}

// Map a DWARF base-type encoding to the CodeView BasicType that ArithmeticSymbol interprets
BasicType basicTypeFromEncoding(Dwarf_Word encoding) {
    switch (encoding) {
        case DW_ATE_float:          return btFloat;
        case DW_ATE_boolean:        return btBool;
        case DW_ATE_unsigned:
        case DW_ATE_unsigned_char:
        case DW_ATE_unsigned_fixed:
        case DW_ATE_UTF:            return btUInt;
        case DW_ATE_signed:
        case DW_ATE_signed_char:
        case DW_ATE_signed_fixed:   return btInt;
        default:                    return btInt;       // treat unknown encodings as signed integers
    }
}

std::unique_ptr<RawSymbol> buildBaseType(Dwarf_Die* type) {

    // Check that type has a size
    Dwarf_Word size = 0;
    if (dwarf_aggregate_size(type, &size) != 0 || size == 0) {
        return nullptr;
    }

    // Fetch type encoding
    Dwarf_Word      encoding = DW_ATE_signed;
    Dwarf_Attribute enc_attr;
    if (dwarf_attr(type, DW_AT_encoding, &enc_attr)) {
        dwarf_formudata(&enc_attr, &encoding);
    }

    auto raw               = std::make_unique<RawSymbol>();
    raw->tag               = SymTagBaseType;
    raw->info.Size         = static_cast<uint32_t>(size);
    raw->basic_type        = basicTypeFromEncoding(encoding);
    raw->bitfield_position = -1;                        // top-level globals are never bitfields
    return raw;
}

// A struct/union member's byte offset from the start of its parent. GCC emits this as a constant, but
// fall back to a DW_OP_plus_uconst location expression just in case.
uint32_t memberOffset(Dwarf_Die* member) {

    // First struct member / any union member has no offset attribute
    Dwarf_Attribute attr;
    if (!dwarf_attr(member, DW_AT_data_member_location, &attr)) {
        return 0; 
    }

    // Return value of attribute if present
    Dwarf_Word offset = 0;
    if (dwarf_formudata(&attr, &offset) == 0) {
        return static_cast<uint32_t>(offset);
    }

    // Fallback method
    Dwarf_Op* expr = nullptr;
    size_t    exprlen = 0;
    if (dwarf_getlocation(&attr, &expr, &exprlen) == 0 && exprlen == 1
        && expr[0].atom == DW_OP_plus_uconst) {
        return static_cast<uint32_t>(expr[0].number);
    }
    return 0;
}

std::unique_ptr<RawSymbol> buildStruct(Dwarf_Die* type) {

    // Fetch type size
    Dwarf_Word size = 0;
    dwarf_aggregate_size(type, &size);

    // High level struct or union details
    auto raw       = std::make_unique<RawSymbol>();
    raw->tag       = SymTagUDT;
    raw->info.Size = static_cast<uint32_t>(size);

    // Walk all children
    Dwarf_Die member;
    if (dwarf_child(type, &member) == 0) {
        do {
            // Ensure this is a struct / union member
            if (dwarf_tag(&member) != DW_TAG_member) {
                continue;
            }

            // Strip type decorators down to base type
            Dwarf_Die member_type;
            if (!resolveType(&member, &member_type)) {
                continue;
            }

            // Construct child type (potentially recursively)
            std::unique_ptr<RawSymbol> child = buildType(&member_type);
            if (!child) {
                continue;
            }

            // Child construction successful, record
            char const* member_name = dwarf_diename(&member);
            child->info.Name        = member_name ? member_name : "<UNKNOWN>";
            child->offset_to_parent = memberOffset(&member);
            raw->children.push_back(std::move(child));

        } while (dwarf_siblingof(&member, &member) == 0);
    }

    return raw;
}

// Element count of one array dimension (DW_TAG_subrange_type). Returns 0 for a flexible/unknown bound.
uint32_t subrangeCount(Dwarf_Die* subrange) {
    Dwarf_Attribute attr;
    Dwarf_Word      value = 0;
    if (dwarf_attr(subrange, DW_AT_count, &attr) && dwarf_formudata(&attr, &value) == 0) {
        return static_cast<uint32_t>(value);
    }
    if (dwarf_attr(subrange, DW_AT_upper_bound, &attr) && dwarf_formudata(&attr, &value) == 0) {
        return static_cast<uint32_t>(value + 1);
    }
    return 0;
}

// NOTE: Nested arrays are supported with one level per DW_TAG_subrange_type dimension (so int a[2][3] becomes an
// array[2] whose element is array[3] of int)
std::unique_ptr<RawSymbol> buildArray(Dwarf_Die* type) {

    // Strip array type decorators
    Dwarf_Die element_type;
    if (!resolveType(type, &element_type)) {
        return nullptr;
    }

    // Build child element type
    std::unique_ptr<RawSymbol> node = buildType(&element_type);
    if (!node) {
        return nullptr;
    }

    // Walk all children
    std::vector<uint32_t> dims;
    Dwarf_Die             subrange;
    if (dwarf_child(type, &subrange) == 0) {
        do {

            // Only consider subranges
            if (dwarf_tag(&subrange) != DW_TAG_subrange_type) {
                continue;
            }

            // We don't support flexible / unknown length arrays
            uint32_t count = subrangeCount(&subrange);
            if (count == 0) {
                return nullptr;
            }
            dims.push_back(count);
        } while (dwarf_siblingof(&subrange, &subrange) == 0);
    }
    if (dims.empty()) {
        return nullptr;
    }

    // Walk dims backwards so elements are in the correct order
    for (size_t i = dims.size(); i-- > 0;) {
        auto array               = std::make_unique<RawSymbol>();
        array->tag               = SymTagArrayType;
        array->array_element_count = dims[i];
        array->info.Size         = dims[i] * node->info.Size;
        array->children.push_back(std::move(node));
        node = std::move(array);
    }
    return node;
}

std::unique_ptr<RawSymbol> buildEnum(Dwarf_Die* type) {

    // Get type size
    Dwarf_Word size = 0;
    if (dwarf_aggregate_size(type, &size) != 0 || size == 0) {
        return nullptr;
    }

    // Create base object
    auto raw       = std::make_unique<RawSymbol>();
    raw->tag       = SymTagEnumerator;
    raw->info.Size = static_cast<uint32_t>(size);

    // Fetch underlying integer type (signedness) if the producer emitted it; default to signed int
    Dwarf_Die       underlying;
    Dwarf_Word      encoding = DW_ATE_signed;
    Dwarf_Attribute enc_attr;
    if (resolveType(type, &underlying) && dwarf_tag(&underlying) == DW_TAG_base_type
        && dwarf_attr(&underlying, DW_AT_encoding, &enc_attr)) {
        dwarf_formudata(&enc_attr, &encoding);
    }
    raw->basic_type = basicTypeFromEncoding(encoding);

    // Walk children
    Dwarf_Die enumerator;
    if (dwarf_child(type, &enumerator) == 0) {
        do {
            // Only consider enumeration nodes
            if (dwarf_tag(&enumerator) != DW_TAG_enumerator) {
                continue;
            }

            // Fetch enumerated constant value
            Dwarf_Sword     value = 0;
            Dwarf_Attribute value_attr;
            if (dwarf_attr(&enumerator, DW_AT_const_value, &value_attr)) {
                dwarf_formsdata(&value_attr, &value);
            }

            // Add enum value to overall enumerated type
            char const* enumerator_name = dwarf_diename(&enumerator);
            auto        child           = std::make_unique<RawSymbol>();
            child->info.Value           = static_cast<uint64_t>(value);
            child->info.Name            = enumerator_name ? enumerator_name : "";
            raw->children.push_back(std::move(child));
        } while (dwarf_siblingof(&enumerator, &enumerator) == 0);
    }
    return raw;
}

std::unique_ptr<RawSymbol> buildType(Dwarf_Die* type) {
    switch (dwarf_tag(type)) {
        case DW_TAG_pointer_type:     return buildPointer(type);
        case DW_TAG_base_type:        return buildBaseType(type);
        case DW_TAG_structure_type:
        case DW_TAG_union_type:       return buildStruct(type);
        case DW_TAG_array_type:       return buildArray(type);
        case DW_TAG_enumeration_type: return buildEnum(type);
        default:                      return nullptr; // e.g. function/void-typed globals
    }
}

// Follow DW_AT_type and strip typedef/const/volatile/restrict wrappers to reach the underlying type
bool resolveType(Dwarf_Die* die, Dwarf_Die* out) {
    Dwarf_Attribute attr;
    if (!dwarf_attr(die, DW_AT_type, &attr) || !dwarf_formref_die(&attr, out)) {
        return false;
    }
    for (int tag = dwarf_tag(out);
         tag == DW_TAG_typedef || tag == DW_TAG_const_type
             || tag == DW_TAG_volatile_type || tag == DW_TAG_restrict_type;
         tag = dwarf_tag(out)) {
        if (!dwarf_attr(out, DW_AT_type, &attr) || !dwarf_formref_die(&attr, out)) {
            return false;
        }
    }
    return true;
}

void processVariable(DwarfModule const& module,
                     Dwarf_Die* var,
                     std::vector<std::unique_ptr<RawSymbol>>& raw_out,
                     std::vector<std::unique_ptr<VariantSymbol>>& root_out) {

    // Fetch variable name or bust
    char const* name = dwarf_diename(var);
    if (!name) {
        return;
    }

    // Only globals with fixed storage: a single-operation DW_OP_addr location expression.
    Dwarf_Attribute loc;
    if (!dwarf_attr(var, DW_AT_location, &loc)) {
        return;
    }
    Dwarf_Op* expr = nullptr;
    size_t    exprlen = 0;
    if (dwarf_getlocation(&loc, &expr, &exprlen) != 0) {
        return;
    }
    if (exprlen != 1 || expr[0].atom != DW_OP_addr) {
        return;
    }

    // Complete address resolution: link-time address + this module's runtime load bias.
    MemoryAddress runtime_addr = static_cast<MemoryAddress>(expr[0].number + module.load_bias);

    // Strip type decorators
    Dwarf_Die type_die;
    if (!resolveType(var, &type_die)) {
        return;
    }

    // Build child type
    std::unique_ptr<RawSymbol> raw = buildType(&type_die);
    if (!raw) {
        return;
    }

    // Non-current modules are prefixed "basename|symbol" so identical globals across multiply-loaded
    // modules don't collide
    raw->info.Name    = module.is_current ? std::string(name) : module.name + "|" + name;
    raw->info.Address = runtime_addr;
    RawSymbol* raw_ptr = raw_out.emplace_back(std::move(raw)).get();
    root_out.push_back(std::make_unique<VariantSymbol>(root_out, raw_ptr));
}

void loadModuleSymbols(DwarfModule const& module,
                       std::vector<std::unique_ptr<RawSymbol>>& raw_out,
                       std::vector<std::unique_ptr<VariantSymbol>>& root_out) {
    Dwarf_Off cu_off = 0;
    Dwarf_Off next_off = 0;
    size_t    header_size = 0;

    // Walk all comput units
    while (dwarf_nextcu(module.dwarf, cu_off, &next_off, &header_size, nullptr, nullptr, nullptr) == 0) {
        Dwarf_Die cu_die;

        // Getch compute unit offset
        if (dwarf_offdie(module.dwarf, cu_off + header_size, &cu_die) != nullptr) {
            Dwarf_Die child;

            // Walk top-level variable list
            if (dwarf_child(&cu_die, &child) == 0) {
                do {
                    if (dwarf_tag(&child) == DW_TAG_variable) {
                        processVariable(module, &child, raw_out, root_out);
                    }
                } while (dwarf_siblingof(&child, &child) == 0);
            }
        }
        cu_off = next_off;
    }
}

// Basename without directory/extension: "/path/tcu1.so" -> "tcu1"
std::string moduleBasename(char const* path) {
    return path ? std::filesystem::path(path).stem().string() : std::string("module");
}

// Context for dwfl_getmodules callbacks
struct ModuleLoadContext {
    Dwfl_Module*                                 self_module;
    std::vector<std::unique_ptr<RawSymbol>>*     raw_out;
    std::vector<std::unique_ptr<VariantSymbol>>* root_out;
};

// Callback for defl_getmodules; invoked per module
int loadOneModule(Dwfl_Module* mod, void** /*userdata*/, char const* name, Dwarf_Addr /*start*/, void* arg) {

    // Skip modules without DWARF debug info
    Dwarf_Addr bias  = 0;
    Dwarf*     dwarf = dwfl_module_getdwarf(mod, &bias);
    if (dwarf == nullptr) {
        return DWARF_CB_OK;
    }

    // Parse module
    auto*      ctx   = static_cast<ModuleLoadContext*>(arg);
    DwarfModule module{moduleBasename(name), dwarf, bias, /*is_current=*/mod == ctx->self_module};
    loadModuleSymbols(module, *ctx->raw_out, *ctx->root_out);
    return DWARF_CB_OK;
}

} // namespace

// Populate the symbol tree from DWARF. Named loadSymbolsFromPdb to match the platform-neutral header
// and the shared default constructor in symbols_common.cpp.
// TODO: Should probably rename this properly and have an #ifdef at the callsite to disambiguate
void DbgHelpSymbols::loadSymbolsFromPdb() {
    static char* debuginfo_path = nullptr;
    Dwfl_Callbacks callbacks = {
        dwfl_linux_proc_find_elf,
        dwfl_standard_find_debuginfo,
        dwfl_offline_section_address,
        &debuginfo_path,
    };

    // Initialize DWARF parser
    Dwfl* dwfl = dwfl_begin(&callbacks);
    if (!dwfl) {
        return;
    }

    // Snapshot every module mapped in the process.  This is an important moment as any libraries loaded
    // after this point will not have thir symbols indexed.  This is just the way procfs works.
    if (dwfl_linux_proc_report(dwfl, getpid()) != 0 || dwfl_report_end(dwfl, nullptr, nullptr) != 0) {
        dwfl_end(dwfl);
        return;
    }

    // Kept alive for the process lifetime.  Normally, reading symbol values only needs the resolved
    // addresses, but naming a pointer's target from an arbitrary address (which can change dynamically)
    // needs the module/symbol tables at the moment of query.
    g_dwfl = dwfl;

    // Get executable name
    static char const anchor      = 0;
    Dwfl_Module*      self_module = dwfl_addrmodule(dwfl, reinterpret_cast<Dwarf_Addr>(&anchor));

    // Load module data
    ModuleLoadContext ctx{self_module, &m_raw_symbols, &m_root_symbols};
    dwfl_getmodules(dwfl, &loadOneModule, &ctx, 0);
}

// Best-effort name for an arbitrary runtime address (a pointer's target), via libdwfl's symbol table.
std::string symbolNameForAddress(MemoryAddress address) {
    // Idiot checks
    if (g_dwfl == nullptr || address == 0) {
        return UNKNOWN_SYMBOL_NAME;
    }

    // Address->name is a static mapping; cache it to avoid repeated lookups while rendering
    static std::unordered_map<MemoryAddress, std::string> name_cache;
    if (auto it = name_cache.find(address); it != name_cache.end()) {
        return it->second;
    }

    // Do full lookup
    std::string  result = UNKNOWN_SYMBOL_NAME;
    Dwfl_Module* mod    = dwfl_addrmodule(g_dwfl, static_cast<Dwarf_Addr>(address));
    char const*  name   = mod ? dwfl_module_addrname(mod, static_cast<GElf_Addr>(address)) : nullptr;
    if (name != nullptr) {
        // Demangle C++ names for readability; plain C names fail demangling and are used as-is.
        int   status    = 0;
        char* demangled = abi::__cxa_demangle(name, nullptr, nullptr, &status);
        result          = (status == 0 && demangled != nullptr) ? demangled : name;
        free(demangled);
    }
    name_cache[address] = result;
    return result;
}

// TODO(dwarf): implement once the type tree is populated.
std::vector<SymbolValue> DbgHelpSymbols::saveSnapshotToMemory() const {
    return {};
}

void DbgHelpSymbols::loadSnapshotFromMemory(std::vector<SymbolValue> const) const {
}
