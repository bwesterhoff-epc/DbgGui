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

// Platform-agnostic parts of DbgHelpSymbols: the singleton, the default constructor, and the
// VariantSymbol-tree query helpers. These operate only on the populated VariantSymbol tree, so they
// are shared by both the Windows (DbgHelp/PDB) and Linux (DWARF) backends. The platform-specific
// population lives in dbghelp_symbols_lookup.cpp / dwarf_symbols_lookup.cpp.

#include "dbghelp_symbols_lookup.h"
#include "str_helpers.h"
#include "fts_fuzzy_match.h"
#include "variant_symbol.h"

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

DbgHelpSymbols::DbgHelpSymbols() {
    loadSymbolsFromPdb();
    // Sort addresses so that lookup for pointed symbol can use binary search on addresses to find the symbol
    std::sort(m_root_symbols.begin(), m_root_symbols.end(), [](std::unique_ptr<VariantSymbol> const& l, std::unique_ptr<VariantSymbol> const& r) {
        return l->getAddress() < r->getAddress();
    });
}

DbgHelpSymbols const& DbgHelpSymbols::getSymbolsFromPdb() {
    static DbgHelpSymbols dbghelp_symbols;
    return dbghelp_symbols;
}

// For name[2][3][4] return {2, 3, 4}
std::vector<size_t> getArrayIndices(std::string const& s) {
    std::vector<size_t> indices;
    size_t start_idx = s.find('[');              // find the first '[' character
    while (start_idx != std::string::npos) {
        size_t end_idx = s.find(']', start_idx); // find the corresponding ']' character
        if (end_idx == std::string::npos) {
            return {};                           // error: no matching ']' found
        }

        std::string idx_str = s.substr(start_idx + 1, end_idx - start_idx - 1); // extract the index string
        int index;
        try {
            index = stoi(idx_str); // convert the index string to an integer
        } catch (...) {
            return {};             // error: index is not a valid integer
        }
        indices.push_back(index);
        start_idx = s.find('[', end_idx); // find the next '[' character
    }
    return indices;
}

VariantSymbol* DbgHelpSymbols::getSymbol(std::string const& name) const {
    std::vector<std::string> split_name = str::split(name, '.');
    std::vector<std::unique_ptr<VariantSymbol>> const* container = &m_root_symbols;
    for (size_t i = 0; i < split_name.size(); ++i) {
        bool last_section = (i == split_name.size() - 1);
        std::string const& member_name = split_name[i];
        bool is_array = member_name.ends_with(']');
        if (is_array) {
            auto left_bracket = member_name.find('[');
            // Pick "name" from "name[xx]"
            std::string array_name = member_name.substr(0, left_bracket);
            // Try find member
            auto it = std::find_if(container->begin(), container->end(), [&](std::unique_ptr<VariantSymbol> const& p) {
                return p->getName() == array_name;
            });
            if (it != container->end()) {
                VariantSymbol* sym = it->get();
                for (size_t idx : getArrayIndices(member_name)) {
                    if (idx < sym->getChildren().size()) {
                        sym = sym->getChildren()[idx].get();
                    } else {
                        return nullptr;
                    }
                }
                if (last_section) {
                    return sym;
                } else {
                    container = &sym->getChildren();
                }
            } else {
                return nullptr;
            }
        } else {
            // Try find member
            auto it = std::find_if(container->begin(), container->end(), [&](std::unique_ptr<VariantSymbol> const& p) {
                return p->getName() == member_name;
            });
            if (it != container->end()) {
                if (last_section) {
                    // Last section -> return pointer to member
                    return it->get();
                } else {
                    // Try find next part of name from children
                    container = &(*it)->getChildren();
                }
            } else {
                return nullptr;
            }
        }
    }
    return nullptr;
}

std::vector<VariantSymbol*> DbgHelpSymbols::findMatchingSymbols(std::string const& name,
                                                                bool recursive,
                                                                int max_count) const {
    std::vector<VariantSymbol*> matching_symbols;
    // Find from all symbols, can be pretty slow
    if (recursive) {
        std::function<void(VariantSymbol*)> find_matching_recursively = [&](VariantSymbol* sym) {
            // Exact match is shown first
            if (name == sym->getFullName()) {
                matching_symbols.insert(matching_symbols.begin(), sym);
            } else if (matching_symbols.size() < max_count
                       && fts::fuzzy_match_simple(name.c_str(), sym->getFullName().c_str())) {
                matching_symbols.push_back(sym);
            }
            // Find children
            for (std::unique_ptr<VariantSymbol> const& child : sym->getChildren()) {
                find_matching_recursively(child.get());
            }
        };
        for (std::unique_ptr<VariantSymbol> const& sym : m_root_symbols) {
            find_matching_recursively(sym.get());
        }
        return matching_symbols;
    }

    std::vector<std::unique_ptr<VariantSymbol>> const* symbols_to_search = &m_root_symbols;
    std::string name_to_search = name;

    // Search only members of a symbol if the name contains "."
    size_t idx = name.rfind('.');
    if (idx != std::string::npos) {
        std::string parent_name = name.substr(0, idx);
        VariantSymbol* parent = getSymbol(parent_name);
        if (parent) {
            symbols_to_search = &parent->getChildren();
            name_to_search = name.substr(idx + 1, name.size());
        }
    }

    for (std::unique_ptr<VariantSymbol> const& sym : *symbols_to_search) {
        // Exact match is shown first
        if (name_to_search == sym->getName()) {
            matching_symbols.insert(matching_symbols.begin(), sym.get());
        } else if (matching_symbols.size() < max_count
                   && fts::fuzzy_match_simple(name_to_search.c_str(), sym->getName().c_str())) {
            matching_symbols.push_back(sym.get());
        }
    }
    return matching_symbols;
}
