// Non-Windows stub for the Windows-only DbgHelp/PDB symbol engine.
//
// Provides stubs so lib_gui builds and runs without the symbol browser or symbol-dependent
// features (Symbols window, snapshot, symbol-based custom signals/scripts).
//
// Additionally, hosts the fts fuzzy-match implementation, which on Windows is compiled via
// the FTS_FUZZY_MATCH_IMPLEMENTATION define in the (excluded) dbghelp_symbols_lookup.cpp.

#define FTS_FUZZY_MATCH_IMPLEMENTATION
#include "fts_fuzzy_match.h"

#include "dbghelp_symbols_lookup.h"
#include "variant_symbol.h"

// ---- DbgHelpSymbols ----
DbgHelpSymbols::DbgHelpSymbols() {}

DbgHelpSymbols const& DbgHelpSymbols::getSymbolsFromPdb() {
    static const DbgHelpSymbols instance;
    return instance;
}

VariantSymbol* DbgHelpSymbols::getSymbol(std::string const&) const {
    return nullptr;
}

std::vector<VariantSymbol*> DbgHelpSymbols::findMatchingSymbols(std::string const&, bool, int) const {
    return {};
}

std::vector<SymbolValue> DbgHelpSymbols::saveSnapshotToMemory() const {
    return {};
}

void DbgHelpSymbols::loadSnapshotFromMemory(std::vector<SymbolValue> const) const {
}

// ---- VariantSymbol ----
ValueSource VariantSymbol::getValueSource() {
    return static_cast<double*>(nullptr);
}

std::string VariantSymbol::valueAsStr() const {
    return {};
}

double VariantSymbol::read() const {
    return 0.0;
}

VariantSymbol* VariantSymbol::getPointedSymbol() const {
    return nullptr;
}
