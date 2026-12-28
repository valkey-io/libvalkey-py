#include "reader.h"
#include "libvalkey.h"

#include <assert.h>
#include <string.h>

#ifndef _MSC_VER
#include "sds.h"
#else
/* Workaround for https://bugs.python.org/issue11717.
 * <valkey/valkey.h> defines ssize_t which can conflict
 * with Python's definition.
 */
typedef char *sds;
extern sds sdsnew(const char *init);
extern void sdsfree(sds s);
#endif

static void Reader_dealloc(libvalkey_ReaderObject *self);
static int Reader_traverse(libvalkey_ReaderObject *self, visitproc visit, void *arg);
static int Reader_init(libvalkey_ReaderObject *self, PyObject *args, PyObject *kwds);
static PyObject *Reader_new(PyTypeObject *type, PyObject *args, PyObject *kwds);
static PyObject *Reader_feed(libvalkey_ReaderObject *self, PyObject *args);
static PyObject *Reader_gets(libvalkey_ReaderObject *self, PyObject *args);
static PyObject *Reader_setmaxbuf(libvalkey_ReaderObject *self, PyObject *arg);
static PyObject *Reader_getmaxbuf(libvalkey_ReaderObject *self);
static PyObject *Reader_len(libvalkey_ReaderObject *self);
static PyObject *Reader_has_data(libvalkey_ReaderObject *self);
static PyObject *Reader_set_encoding(libvalkey_ReaderObject *self, PyObject *args, PyObject *kwds);
static PyObject *Reader_convertSetsToLists(PyObject *self, void *closure);

static PyMethodDef libvalkey_ReaderMethods[] = {
    {"feed", (PyCFunction)Reader_feed, METH_VARARGS, NULL },
    {"gets", (PyCFunction)Reader_gets, METH_VARARGS, NULL },
    {"setmaxbuf", (PyCFunction)Reader_setmaxbuf, METH_O, NULL },
    {"getmaxbuf", (PyCFunction)Reader_getmaxbuf, METH_NOARGS, NULL },
    {"len", (PyCFunction)Reader_len, METH_NOARGS, NULL },
    {"has_data", (PyCFunction)Reader_has_data, METH_NOARGS, NULL },
    {"set_encoding", (PyCFunction)Reader_set_encoding, METH_VARARGS | METH_KEYWORDS, NULL },
    { NULL }  /* Sentinel */
};

static PyGetSetDef libvalkey_ReaderGetSet[] = {
    {"convertSetsToLists", (getter)Reader_convertSetsToLists, NULL, NULL, NULL},
    {NULL}  /* Sentinel */
};

static PyType_Slot libvalkey_ReaderSlots[] = {
    {Py_tp_dealloc, (void *)Reader_dealloc},
    {Py_tp_traverse, (void *)Reader_traverse},
    {Py_tp_methods, (void *)libvalkey_ReaderMethods},
    {Py_tp_getset, (void *)libvalkey_ReaderGetSet},
    {Py_tp_init, (void *)Reader_init},
    {Py_tp_new, (void *)Reader_new},
    {Py_tp_doc, (void *)"Valkey protocol reader"},
    {0, NULL},
};

PyType_Spec libvalkey_ReaderSpec = {
    MOD_LIBVALKEY ".Reader",        /* name */
    sizeof(libvalkey_ReaderObject), /* basicsize */
    0,                              /* itemsize */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC, /* flags */
    libvalkey_ReaderSlots,
};

/* Every method accesses the Reader inside a critical section, which serializes
 * threads. That is not enough for gets() and __init__(), which can run Python
 * code (callbacks, codecs, finalizers): the critical section may be suspended
 * meanwhile, and the code may call the Reader itself. So they mark the Reader
 * busy, and raise RuntimeError if it already is. A lock held throughout would
 * deadlock when a callback uses its own Reader.
 *
 * feed() and set_encoding() are fine at such a point, except while a string is
 * being decoded, see createDecodedString(). Otherwise the parser uses no pointer
 * into its buffer after a callback, and only moves its position relatively.
 *
 * Call with the critical section held. */
static int Reader_enter(libvalkey_ReaderObject *self) {
    if (self->busy) {
        PyErr_SetString(PyExc_RuntimeError,
                        "Reader is already in use by a callback or another thread");
        return -1;
    }
    self->busy = 1;
    return 0;
}

static void Reader_leave(libvalkey_ReaderObject *self) {
    self->busy = 0;
}

static void *tryParentize(const valkeyReadTask *task, PyObject *obj) {
    libvalkey_ReaderObject *self = (libvalkey_ReaderObject*)task->privdata;
    if (task && task->parent) {
        PyObject *parent = (PyObject*)task->parent->obj;
        switch (task->parent->type) {
            case VALKEY_REPLY_MAP:
                if (task->idx % 2 == 0) {
                    /* Save the object as a key. */
                    self->pendingObject = obj;
                } else {
                    if (self->pendingObject == NULL) {
                        Py_DECREF(obj);
                        return NULL;
                    }
                    int x = PyDict_SetItem(parent, self->pendingObject, obj);
                    Py_DECREF(obj);
                    Py_DECREF(self->pendingObject);
                    self->pendingObject = NULL;
                    if (x < 0) {
                        return NULL;
                    }
                }
                break;
            case VALKEY_REPLY_SET:
                if (!self->convertSetsToLists) {
                    assert(PyAnySet_CheckExact(parent));
                    int x = PySet_Add(parent, obj);
                    Py_DECREF(obj);
                    if (x < 0) {
                        return NULL;
                    }
                    break;
                }
                /* fallthrough */
            default:
                assert(PyList_CheckExact(parent));
                if (PyList_SetItem(parent, task->idx, obj) < 0) {
                    Py_DECREF(obj);
                    return NULL;
                }
        }
    }
    return obj;
}

static PyObject *createDecodedString(libvalkey_ReaderObject *self, const char *str, size_t len) {
    PyObject *obj;

    if (self->encoding == NULL || !self->shouldDecode) {
        obj = PyBytes_FromStringAndSize(str, len);
    } else {
        /* Decoding may run Python code, which must not free these strings, nor
         * the reader's buffer that str points into. */
        self->decoding++;
        obj = PyUnicode_Decode(str, len, self->encoding, self->errors);
        self->decoding--;
        if (obj == NULL) {
            /* Store error when this is the first. */
            if (self->error.ptype == NULL)
                PyErr_Fetch(&(self->error.ptype), &(self->error.pvalue),
                        &(self->error.ptraceback));

            /* Return Py_None as placeholder to let the error bubble up and
             * be used when a full reply in Reader#gets(). */
            obj = Py_None;
            Py_INCREF(obj);
            PyErr_Clear();
        }
    }

    assert(obj != NULL);
    return obj;
}

static void *createError(PyObject *errorCallable, char *errstr, size_t len) {
    PyObject *obj, *errmsg;

    errmsg = PyUnicode_DecodeUTF8(errstr, len, "replace");
    assert(errmsg != NULL); /* TODO: properly handle OOM etc */

    obj = PyObject_CallFunctionObjArgs(errorCallable, errmsg, NULL);
    Py_DECREF(errmsg);
    /* obj can be NULL if custom error class raised another exception */

    return obj;
}

static void *createStringObject(const valkeyReadTask *task, char *str, size_t len) {
    libvalkey_ReaderObject *self = (libvalkey_ReaderObject*)task->privdata;
    PyObject *obj;

    if (task->type == VALKEY_REPLY_ERROR) {
        obj = createError(self->replyErrorClass, str, len);
        if (obj == NULL) {
            if (self->error.ptype == NULL)
                PyErr_Fetch(&(self->error.ptype), &(self->error.pvalue),
                        &(self->error.ptraceback));
            obj = Py_None;
            Py_INCREF(obj);
        }
    } else {
        if (task->type == VALKEY_REPLY_VERB) {
            /* Skip 4 bytes of verbatim type header. */
            memmove(str, str+4, len);
            len -= 4;
        }
        obj = createDecodedString(self, str, len);
    }
    return tryParentize(task, obj);
}

static void *createArrayObject(const valkeyReadTask *task, size_t elements) {
    libvalkey_ReaderObject *self = (libvalkey_ReaderObject*)task->privdata;
    PyObject *obj;
    switch (task->type) {
        case VALKEY_REPLY_MAP:
            obj = PyDict_New();
            break;
        case VALKEY_REPLY_SET:
            if (!self->convertSetsToLists) {
                obj = PySet_New(NULL);
                break;
            }
            /* fallthrough */
        default:
            obj = PyList_New(elements);
    }
    return tryParentize(task, obj);
}

static void *createIntegerObject(const valkeyReadTask *task, long long value) {
    PyObject *obj;
    obj = PyLong_FromLongLong(value);
    return tryParentize(task, obj);
}

static void *createDoubleObject(const valkeyReadTask *task, double value, char *str, size_t le) {
    PyObject *obj;
    obj = PyFloat_FromDouble(value);
    return tryParentize(task, obj);
}

static void *createNilObject(const valkeyReadTask *task) {
    PyObject *obj = Py_None;
    Py_INCREF(obj);
    return tryParentize(task, obj);
}

static void *createBoolObject(const valkeyReadTask *task, int bval) {
    PyObject *obj;
    obj = PyBool_FromLong((long)bval);
    return tryParentize(task, obj);
}

static void freeObject(void *obj) {
    Py_XDECREF(obj);
}

valkeyReplyObjectFunctions libvalkey_ObjectFunctions = {
    createStringObject,  // void *(*createString)(const valkeyReadTask*, char*, size_t);
    createArrayObject,   // void *(*createArray)(const valkeyReadTask*, size_t);
    createIntegerObject, // void *(*createInteger)(const valkeyReadTask*, long long);
    createDoubleObject,  // void *(*createDoubleObject)(const valkeyReadTask*, double, char*, size_t);
    createNilObject,     // void *(*createNil)(const valkeyReadTask*);
    createBoolObject,    // void *(*createBoolObject)(const valkeyReadTask*, int);
    freeObject           // void (*freeObject)(void*);
};

static void Reader_dealloc(libvalkey_ReaderObject *self) {
    PyTypeObject *type = Py_TYPE((PyObject *)self);

    PyObject_GC_UnTrack(self);
    sdsfree(self->encoding);
    sdsfree(self->errors);
    valkeyReaderFree(self->reader);
    Py_CLEAR(self->protocolErrorClass);
    Py_CLEAR(self->replyErrorClass);
    Py_CLEAR(self->notEnoughDataObject);

    freefunc tp_free = (freefunc)PyType_GetSlot(type, Py_tp_free);
    tp_free((PyObject *)self);
    // PyType_GenericAlloc took a reference to the heap type for this instance.
    Py_DECREF(type);
}

static int Reader_traverse(libvalkey_ReaderObject *self, visitproc visit, void *arg) {
    // The instance holds a reference to its (heap) type; GC has to see it.
    Py_VISIT(Py_TYPE((PyObject *)self));
    Py_VISIT(self->protocolErrorClass);
    Py_VISIT(self->replyErrorClass);
    Py_VISIT(self->notEnoughDataObject);
    return 0;
}

/* Releasing the old object can run Python code, so do it last. */
static void replaceObject(PyObject **target, PyObject *value) {
    PyObject *old = *target;
    Py_INCREF(value);
    *target = value;
    Py_DECREF(old);
}

static int _Reader_set_exception(PyObject **target, PyObject *value) {
    int callable;
    callable = PyCallable_Check(value);

    if (callable == 0) {
        PyErr_SetString(PyExc_TypeError, "Expected a callable");
        return 0;
    }

    replaceObject(target, value);
    return 1;
}

/* Looking up a codec can run Python code, so do it before locking the Reader. */
static int checkEncoding(char *encoding, char *errors) {
    PyObject *codecs, *result;

    if (encoding) {  // validate that the encoding exists, raises LookupError if not
        codecs = PyImport_ImportModule("codecs");
        if (!codecs)
            return -1;
        result = PyObject_CallMethod(codecs, "lookup", "s", encoding);
        Py_DECREF(codecs);
        if (!result)
            return -1;
        Py_DECREF(result);
    }

    if (errors) {   // validate that the error handler exists, raises LookupError if not
        codecs = PyImport_ImportModule("codecs");
        if (!codecs)
            return -1;
        result = PyObject_CallMethod(codecs, "lookup_error", "s", errors);
        Py_DECREF(codecs);
        if (!result)
            return -1;
        Py_DECREF(result);
    }

    return 0;
}

static int _Reader_set_encoding(libvalkey_ReaderObject *self, char *encoding, char *errors) {
    /* The strings from PyArg_ParseTuple's "z" format only live for the duration
     * of the call, so the reader keeps its own copies. */
    sds encoding_copy = NULL;
    sds errors_copy;

    if (self->decoding) {
        PyErr_SetString(PyExc_RuntimeError,
                        "cannot change the encoding while a reply is being decoded");
        return -1;
    }

    if (encoding) {
        encoding_copy = sdsnew(encoding);
        if (encoding_copy == NULL) {
            PyErr_NoMemory();
            return -1;
        }
    }

    errors_copy = sdsnew(errors ? errors : "strict");
    if (errors_copy == NULL) {
        sdsfree(encoding_copy);
        PyErr_NoMemory();
        return -1;
    }

    sdsfree(self->encoding);
    sdsfree(self->errors);
    self->encoding = encoding_copy;
    self->errors = errors_copy;

    return 0;
}

static int _Reader_configure(libvalkey_ReaderObject *self, PyObject *protocolErrorClass,
                             PyObject *replyErrorClass, PyObject *notEnoughData,
                             int convertSetsToLists, char *encoding, char *errors) {
    if (protocolErrorClass)
        if (!_Reader_set_exception(&self->protocolErrorClass, protocolErrorClass))
            return -1;

    if (replyErrorClass)
        if (!_Reader_set_exception(&self->replyErrorClass, replyErrorClass))
            return -1;

    if (notEnoughData)
        replaceObject(&self->notEnoughDataObject, notEnoughData);

    self->convertSetsToLists = convertSetsToLists;

    return _Reader_set_encoding(self, encoding, errors);
}

static int Reader_init(libvalkey_ReaderObject *self, PyObject *args, PyObject *kwds) {
    static char *kwlist[] = {
        "protocolError",
        "replyError",
        "encoding",
        "errors",
        "notEnoughData",
        "convertSetsToLists",
        NULL,
    };
    PyObject *protocolErrorClass = NULL;
    PyObject *replyErrorClass = NULL;
    PyObject *notEnoughData = NULL;
    char *encoding = NULL;
    char *errors = NULL;
    int convertSetsToLists = 0;
    int res = -1;

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "|OOzzOp", kwlist,
        &protocolErrorClass, &replyErrorClass, &encoding, &errors, &notEnoughData, &convertSetsToLists))
            return -1;

    if (checkEncoding(encoding, errors) == -1)
        return -1;

    BEGIN_CRITICAL_SECTION(self);
    if (Reader_enter(self) == 0) {
        res = _Reader_configure(self, protocolErrorClass, replyErrorClass,
                                notEnoughData, convertSetsToLists, encoding, errors);
        Reader_leave(self);
    }
    END_CRITICAL_SECTION();
    return res;
}

static PyObject *Reader_new(PyTypeObject *type, PyObject *args, PyObject *kwds) {
    libvalkey_ReaderObject *self;
    self = (libvalkey_ReaderObject*)PyType_GenericAlloc(type, 0);
    if (self != NULL) {
        self->reader = valkeyReaderCreateWithFunctions(NULL);
        self->reader->fn = &libvalkey_ObjectFunctions;
        self->reader->privdata = self;

        self->encoding = NULL;
        self->errors = NULL;
        self->notEnoughDataObject = Py_False;
        self->shouldDecode = 1;
        self->decoding = 0;
        self->busy = 0;
        self->pendingObject = NULL;
        self->convertSetsToLists = 0;
        LOCK_MODULE();
        self->protocolErrorClass = LIBVALKEY_STATE->VkErr_ProtocolError;
        self->replyErrorClass = LIBVALKEY_STATE->VkErr_ReplyError;
        Py_INCREF(self->protocolErrorClass);
        Py_INCREF(self->replyErrorClass);
        UNLOCK_MODULE();
        Py_INCREF(self->notEnoughDataObject);

        self->error.ptype = NULL;
        self->error.pvalue = NULL;
        self->error.ptraceback = NULL;
    }
    return (PyObject*)self;
}

static PyObject *Reader_feed(libvalkey_ReaderObject *self, PyObject *args) {
    Py_buffer buf;
    Py_ssize_t off = 0;
    Py_ssize_t len = -1;
    int res = -1;

    if (!PyArg_ParseTuple(args, "s*|nn", &buf, &off, &len)) {
        return NULL;
    }

    if (len == -1) {
      len = buf.len - off;
    }

    if (off < 0 || len < 0) {
      PyErr_SetString(PyExc_ValueError, "negative input");
      goto error;
    }

    if ((off + len) > buf.len) {
      PyErr_SetString(PyExc_ValueError, "input is larger than buffer size");
      goto error;
    }

    BEGIN_CRITICAL_SECTION(self);
    if (self->decoding) {
        PyErr_SetString(PyExc_RuntimeError,
                        "cannot feed the Reader while a reply is being decoded");
    } else {
        valkeyReaderFeed(self->reader, (char *)buf.buf + off, len);
        res = 0;
    }
    END_CRITICAL_SECTION();
    if (res == -1)
        goto error;

    PyBuffer_Release(&buf);
    Py_RETURN_NONE;

error:
    PyBuffer_Release(&buf);
    return NULL;
}

static PyObject *_Reader_get_reply(libvalkey_ReaderObject *self) {
    PyObject *obj;

    if (valkeyReaderGetReply(self->reader, (void**)&obj) == VALKEY_ERR) {
        PyObject *err = NULL;
        char *errstr = valkeyReaderGetError(self->reader);
        /* This is a hack to avoid
         * "SystemError: class returned a result with an exception set".
         * It is caused by the fact that one of callbacks already set an
         * exception (i.e. failed PyDict_SetItem). Calling createError()
         * after an exception is set will raise SystemError as per
         * https://github.com/python/cpython/issues/67759.
         * Hence, only call createError() if there is no exception set.
         */
        if (PyErr_Occurred() == NULL) {
            /* protocolErrorClass might be a callable. call it, then use it's type */
            err = createError(self->protocolErrorClass, errstr, strlen(errstr));
        }
        if (err != NULL) {
            obj = PyObject_Type(err);
            PyErr_SetString(obj, errstr);
            Py_DECREF(obj);
            Py_DECREF(err);
        }
        return NULL;
    }

    if (obj == NULL) {
        Py_INCREF(self->notEnoughDataObject);
        return self->notEnoughDataObject;
    } else {
        /* Restore error when there is one. */
        if (self->error.ptype != NULL) {
            Py_DECREF(obj);
            PyErr_Restore(self->error.ptype, self->error.pvalue,
                    self->error.ptraceback);
            self->error.ptype = NULL;
            self->error.pvalue = NULL;
            self->error.ptraceback = NULL;
            return NULL;
        }
        return obj;
    }
}

static PyObject *Reader_gets(libvalkey_ReaderObject *self, PyObject *args) {
    int shouldDecode = 1;
    PyObject *res = NULL;

    if (!PyArg_ParseTuple(args, "|i", &shouldDecode)) {
        return NULL;
    }

    BEGIN_CRITICAL_SECTION(self);
    if (Reader_enter(self) == 0) {
        self->shouldDecode = shouldDecode;
        res = _Reader_get_reply(self);
        Reader_leave(self);
    }
    END_CRITICAL_SECTION();
    return res;
}

static PyObject *Reader_setmaxbuf(libvalkey_ReaderObject *self, PyObject *arg) {
    long maxbuf;

    if (arg == Py_None)
        maxbuf = VALKEY_READER_MAX_BUF;
    else {
        maxbuf = PyLong_AsLong(arg);
        if (maxbuf < 0) {
            if (!PyErr_Occurred())
                PyErr_SetString(PyExc_ValueError,
                                "maxbuf value out of range");
            return NULL;
        }
    }
    BEGIN_CRITICAL_SECTION(self);
    self->reader->maxbuf = maxbuf;
    END_CRITICAL_SECTION();

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *Reader_getmaxbuf(libvalkey_ReaderObject *self) {
    size_t maxbuf;
    BEGIN_CRITICAL_SECTION(self);
    maxbuf = self->reader->maxbuf;
    END_CRITICAL_SECTION();
    return PyLong_FromSize_t(maxbuf);
}

static PyObject *Reader_len(libvalkey_ReaderObject *self) {
    size_t len;
    BEGIN_CRITICAL_SECTION(self);
    len = self->reader->len;
    END_CRITICAL_SECTION();
    return PyLong_FromSize_t(len);
}

static PyObject *Reader_has_data(libvalkey_ReaderObject *self) {
    int hasData;
    BEGIN_CRITICAL_SECTION(self);
    hasData = self->reader->pos < self->reader->len;
    END_CRITICAL_SECTION();
    if (hasData)
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static PyObject *Reader_set_encoding(libvalkey_ReaderObject *self, PyObject *args, PyObject *kwds) {
    static char *kwlist[] = { "encoding", "errors", NULL };
    char *encoding = NULL;
    char *errors = NULL;
    int res = -1;

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "|zz", kwlist, &encoding, &errors))
        return NULL;

    if (checkEncoding(encoding, errors) == -1)
        return NULL;

    BEGIN_CRITICAL_SECTION(self);
    res = _Reader_set_encoding(self, encoding, errors);
    END_CRITICAL_SECTION();
    if (res == -1)
        return NULL;

    Py_RETURN_NONE;

}

static PyObject *Reader_convertSetsToLists(PyObject *obj, void *closure) {
    libvalkey_ReaderObject *self = (libvalkey_ReaderObject*)obj;
    PyObject *result;
    int convertSetsToLists;
    BEGIN_CRITICAL_SECTION(self);
    convertSetsToLists = self->convertSetsToLists;
    END_CRITICAL_SECTION();
    result = PyBool_FromLong(convertSetsToLists);
    Py_INCREF(result);
    return result;
}
