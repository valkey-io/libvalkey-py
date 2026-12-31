#include "libvalkey.h"
#include "reader.h"
#include "pack.h"

static int libvalkey_ModuleTraverse(PyObject *m, visitproc visit, void *arg) {
    Py_VISIT(GET_STATE(m)->VkErr_Base);
    Py_VISIT(GET_STATE(m)->VkErr_ProtocolError);
    Py_VISIT(GET_STATE(m)->VkErr_ReplyError);
    return 0;
}

static int libvalkey_ModuleClear(PyObject *m) {
    Py_CLEAR(GET_STATE(m)->VkErr_Base);
    Py_CLEAR(GET_STATE(m)->VkErr_ProtocolError);
    Py_CLEAR(GET_STATE(m)->VkErr_ReplyError);
    return 0;
}

static PyObject*
py_pack_command(PyObject* self, PyObject* cmd)
{
    return pack_command(cmd);
}

PyDoc_STRVAR(pack_command_doc, "Pack a series of arguments into the Valkey protocol");

PyMethodDef pack_command_method = {
    "pack_command",                 /* The name as a C string. */
    (PyCFunction) py_pack_command,  /* The C function to invoke. */
    METH_O,                         /* Flags telling Python how to invoke */
    pack_command_doc,               /* The docstring as a C string. */
};


PyMethodDef methods[] = {
    {"pack_command", (PyCFunction) py_pack_command, METH_O, pack_command_doc},
    {NULL},
};

static struct PyModuleDef libvalkey_ModuleDef = {
    PyModuleDef_HEAD_INIT,
    MOD_LIBVALKEY,
    NULL,
    sizeof(struct libvalkey_ModuleState), /* m_size */
    methods, /* m_methods */
    NULL, /* m_reload */
    libvalkey_ModuleTraverse, /* m_traverse */
    libvalkey_ModuleClear, /* m_clear */
    NULL /* m_free */
};

/* Keep pointer around for other classes to access the module state. */
PyObject *mod_libvalkey;
#ifdef Py_GIL_DISABLED
PyMutex mod_libvalkey_mutex;
#endif

PyMODINIT_FUNC PyInit_libvalkey(void)

{
    PyObject *module = PyModule_Create(&libvalkey_ModuleDef);
    if (module == NULL) {
        return NULL;
    }

#ifdef Py_GIL_DISABLED
    if (PyUnstable_Module_SetGIL(module, Py_MOD_GIL_NOT_USED) < 0) {
        Py_DECREF(module);
        return NULL;
    }
#endif

    /* Setup custom exceptions */
    GET_STATE(module)->VkErr_Base =
        PyErr_NewException(MOD_LIBVALKEY ".LibvalkeyError", PyExc_Exception, NULL);
    GET_STATE(module)->VkErr_ProtocolError =
        PyErr_NewException(MOD_LIBVALKEY ".ProtocolError", GET_STATE(module)->VkErr_Base, NULL);
    GET_STATE(module)->VkErr_ReplyError =
        PyErr_NewException(MOD_LIBVALKEY ".ReplyError", GET_STATE(module)->VkErr_Base, NULL);

    Py_INCREF(GET_STATE(module)->VkErr_Base);
    PyModule_AddObject(module, "LibvalkeyError", GET_STATE(module)->VkErr_Base);
    Py_INCREF(GET_STATE(module)->VkErr_ProtocolError);
    PyModule_AddObject(module, "ProtocolError", GET_STATE(module)->VkErr_ProtocolError);
    Py_INCREF(GET_STATE(module)->VkErr_ReplyError);
    PyModule_AddObject(module, "ReplyError", GET_STATE(module)->VkErr_ReplyError);

    PyObject *reader_type = PyType_FromSpec(&libvalkey_ReaderSpec);
    if (reader_type == NULL) {
        Py_DECREF(module);
        return NULL;
    }
    if (PyModule_AddObject(module, "Reader", reader_type) < 0) {
        Py_DECREF(reader_type);
        Py_DECREF(module);
        return NULL;
    }

    /* Other threads may be creating Readers if this is not the first import. */
    LOCK_MODULE();
    mod_libvalkey = module;
    UNLOCK_MODULE();

    return module;
}
