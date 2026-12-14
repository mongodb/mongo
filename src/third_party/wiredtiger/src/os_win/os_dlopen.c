/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include "wt_internal.h"

/*
 * __report_last_win32_error --
 *     Report the last Win32 error and return its mapped error code.
 */
static int
__report_last_win32_error(WT_SESSION_IMPL *session)
{
    const DWORD win_error = __wt_getlasterror();
    const int ret = __wt_map_windows_error(win_error);
    const char *msg = __wt_formatmessage(session, win_error);

    WT_RET_MSG(session, ret, "Windows library loader: Win32 error %lu: %s", win_error, msg);
}

/*
 * __get_current_exe_handle --
 *     Get a handle to the running executable.
 */
static int
__get_current_exe_handle(WT_SESSION_IMPL *session, void **handlep)
{
    *handlep = NULL;

    HMODULE handle;
    if (GetModuleHandleExW(0, NULL, &handle) == FALSE)
        return (__report_last_win32_error(session));

    *handlep = handle;
    return (0);
}

/*
 * __utf8_to_utf16 --
 *     Convert a UTF-8 string to UTF-16.
 */
static int
__utf8_to_utf16(WT_SESSION_IMPL *session, const char *utf8, wchar_t **resultp)
{
    *resultp = NULL;
    wchar_t *utf16 = NULL;

    /* Determine the required output buffer size. */
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, NULL, 0);
    if (size == 0)
        goto err;

    /* Allocate the buffer and convert to UTF-16. */
    WT_RET(__wt_calloc_def(session, (size_t)size, &utf16));
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, utf16, size) == 0)
        goto err;

    *resultp = utf16;
    return (0);

err: {
    const int ret = __report_last_win32_error(session);
    __wt_free(session, utf16);
    return (ret);
}
}

/*
 * __dlopen_handle --
 *     Open the DLL at the given path. If no path was given, open the current executable.
 */
static int
__dlopen_handle(WT_SESSION_IMPL *session, const char *path, void **handlep)
{
    WT_DECL_RET;

    if (path == NULL)
        return (__get_current_exe_handle(session, handlep));

    *handlep = NULL;
    wchar_t *wide_path;
    WT_RET(__utf8_to_utf16(session, path, &wide_path));

    *handlep = LoadLibraryExW(wide_path, NULL, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (*handlep == NULL)
        ret = __report_last_win32_error(session);

    __wt_free(session, wide_path);
    return (ret);
}

/*
 * __wt_dlopen --
 *     Open a dynamic library.
 */
int
__wt_dlopen(WT_SESSION_IMPL *session, const char *path, WT_DLH **dlhp)
{
    WT_DECL_RET;
    WT_DLH *dlh;

    WT_RET(__wt_calloc_one(session, &dlh));
    WT_ERR(__wt_strdup(session, path == NULL ? "local" : path, &dlh->name));
    WT_ERR(__dlopen_handle(session, path, &dlh->handle));
    *dlhp = dlh;

    if (0) {
err:
        __wt_free(session, dlh->name);
        __wt_free(session, dlh);
    }

    return (ret);
}

/*
 * __wt_dlsym --
 *     Lookup a symbol in a dynamic library.
 */
int
__wt_dlsym(WT_SESSION_IMPL *session, WT_DLH *dlh, const char *name, bool fail, void *sym_ret)
{
    WT_DECL_RET;
    DWORD windows_error;
    void *sym;

    *(void **)sym_ret = NULL;

    sym = GetProcAddress(dlh->handle, name);
    if (sym == NULL && fail) {
        windows_error = __wt_getlasterror();
        ret = __wt_map_windows_error(windows_error);
        __wt_err(session, ret, "GetProcAddress: %s in %s: %s", name, dlh->name,
          __wt_formatmessage(session, windows_error));
        WT_RET(ret);
    }

    *(void **)sym_ret = sym;
    return (0);
}

/*
 * __wt_dlclose --
 *     Close a dynamic library
 */
int
__wt_dlclose(WT_SESSION_IMPL *session, WT_DLH *dlh)
{
    WT_DECL_RET;
    DWORD windows_error;

    if (FreeLibrary(dlh->handle) == FALSE) {
        windows_error = __wt_getlasterror();
        ret = __wt_map_windows_error(windows_error);
        __wt_err(session, ret, "FreeLibrary: %s: %s", dlh->name,
          __wt_formatmessage(session, windows_error));
    }

    __wt_free(session, dlh->name);
    __wt_free(session, dlh);
    return (ret);
}
