#ifndef __READER_H
#define __READER_H

#include "valkey/valkey.h"
#include <Python.h>

typedef struct {
    PyObject_HEAD
    valkeyReader *reader;
    /* sds strings owned by the reader, freed with sdsfree();
     * NULL encoding means "return bytes". */
    char *encoding;
    char *errors;
    int shouldDecode;
    /* Number of decodes in progress; encoding and errors must not be freed
     * while it is non-zero. */
    int decoding;
    PyObject *protocolErrorClass;
    PyObject *replyErrorClass;
    PyObject *notEnoughDataObject;
    int convertSetsToLists;

    PyObject *pendingObject;

    /* Stores error object in between incomplete calls to #gets, in order to
     * only set the error once a full reply has been read. Otherwise, the
     * reader could get in an inconsistent state. */
    struct {
        PyObject *ptype;
        PyObject *pvalue;
        PyObject *ptraceback;
    } error;
} libvalkey_ReaderObject;

extern PyType_Spec libvalkey_ReaderSpec;
extern valkeyReplyObjectFunctions libvalkey_ObjectFunctions;

#endif
