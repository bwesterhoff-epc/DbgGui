/* Non-Windows stub for the native file dialog. The Win32 backend (nfd_win.cpp) is excluded on
 * other platforms; a functional Linux port would add an nfd_gtk / xdg-portal backend. These stubs
 * report NFD_CANCEL so callers treat the result as "no file selected" -- no dialog, no error path.
 * (NFD_GetError / NFD_PathSet_* are provided by the cross-platform nfd_common.c.) */

#include <stddef.h>
#include "nfd_common.h"

nfdresult_t NFD_OpenDialog(const nfdchar_t *filterList, const nfdchar_t *defaultPath, nfdchar_t **outPath) {
    (void)filterList;
    (void)defaultPath;
    if (outPath) {
        *outPath = NULL;
    }
    return NFD_CANCEL;
}

nfdresult_t NFD_OpenDialogMultiple(const nfdchar_t *filterList, const nfdchar_t *defaultPath, nfdpathset_t *outPaths) {
    (void)filterList;
    (void)defaultPath;
    (void)outPaths;
    return NFD_CANCEL;
}

nfdresult_t NFD_SaveDialog(const nfdchar_t *filterList, const nfdchar_t *defaultPath, nfdchar_t **outPath) {
    (void)filterList;
    (void)defaultPath;
    if (outPath) {
        *outPath = NULL;
    }
    return NFD_CANCEL;
}
