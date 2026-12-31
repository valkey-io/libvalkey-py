#ifndef __LIBVALKEY_PY_H
#define __LIBVALKEY_PY_H

#include <Python.h>
#include <valkey/read.h>

#ifndef PyMODINIT_FUNC	/* declarations for DLL import/export */
#define PyMODINIT_FUNC void
#endif

/* Per-object locks for free-threaded builds; elsewhere the GIL does the job.
 * Not using Python's macros unconditionally keeps their symbols, which older
 * versions lack, out of the abi3 wheel. Do not return or goto out of the block. */
#ifdef Py_GIL_DISABLED
#define BEGIN_CRITICAL_SECTION(op) Py_BEGIN_CRITICAL_SECTION(op)
#define END_CRITICAL_SECTION() Py_END_CRITICAL_SECTION()
#else
#define BEGIN_CRITICAL_SECTION(op) {
#define END_CRITICAL_SECTION() }
#endif

#ifndef MOD_LIBVALKEY
#define MOD_LIBVALKEY "libvalkey"
#endif

struct libvalkey_ModuleState {
    PyObject *VkErr_Base;
    PyObject *VkErr_ProtocolError;
    PyObject *VkErr_ReplyError;
};

#define GET_STATE(__s) ((struct libvalkey_ModuleState*)PyModule_GetState(__s))

/* Keep pointer around for other classes to access the module state. Importing
 * the module again replaces it, so hold the module lock while using it. */
extern PyObject *mod_libvalkey;
#ifdef Py_GIL_DISABLED
extern PyMutex mod_libvalkey_mutex;
#define LOCK_MODULE() PyMutex_Lock(&mod_libvalkey_mutex)
#define UNLOCK_MODULE() PyMutex_Unlock(&mod_libvalkey_mutex)
#else
#define LOCK_MODULE()
#define UNLOCK_MODULE()
#endif
#define LIBVALKEY_STATE (GET_STATE(mod_libvalkey))

PyMODINIT_FUNC PyInit_libvalkey(void);

#endif
