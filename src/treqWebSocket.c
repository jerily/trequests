/**
 * Copyright Jerily LTD. All Rights Reserved.
 * SPDX-License-Identifier: MIT.
 */
#include "treqWebSocket.h"
#include "treqSession.h"
#include "treqRequestAuth.h"

static int unsupported(Tcl_Interp *interp) {
    SetResult("WebSocket protocol unavailable in this build of trequests or libcurl");
    Tcl_SetErrorCode(interp, "TREQUESTS", "WEBSOCKET", "UNSUPPORTED", NULL);
    return TCL_ERROR;
}

#ifndef TREQUESTS_HAS_CURL_WS
int treq_WebSocketCmd(ClientData data, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[]) {
    UNUSED(data);
    UNUSED(objc);
    UNUSED(objv);
    return unsupported(interp);
}
#else
#include <openssl/evp.h>
#include <openssl/rand.h>

typedef enum { CONNECTING, OPEN, CLOSING, CLOSED, FAILED } State;
static const char *const states[] = {"connecting", "open", "closing", "closed", "error"};

typedef struct Frame {
    struct Frame *next;
    unsigned flags;
    size_t length, offset;
    unsigned char bytes[];
} Frame;

typedef struct {
    Tcl_Interp *interp;
    Tcl_Command token;
    treq_SessionType *session;
    Tcl_Obj *callback, *error, *protocols, *peerClose;
    Tcl_Encoding utf8;
    State state;
    CURL *easy;
    CURLM *multi;
    curl_socket_t socket;
    struct curl_slist *headers;
    char curlError[CURL_ERROR_SIZE];
    unsigned char accept[29]; /* Base64 of the 20-byte handshake digest */

    Tcl_TimerToken wake, deadline;
    int closeTimeout;
    size_t maxMessage, maxQueue, buffered;
    Frame *head, *tail;
    unsigned queued;
    Tcl_DString message, control;
} WebSocket;

static void drive(ClientData data);

static void cancelTimer(Tcl_TimerToken *timer) {
    if (*timer) Tcl_DeleteTimerHandler(*timer);
    *timer = NULL;
}

static void wakeAfter(WebSocket *ws, int ms) {
    cancelTimer(&ws->wake);
    ws->wake = Tcl_CreateTimerHandler(ms, drive, ws);
}

static void dropFrame(WebSocket *ws) {
    Frame *frame = ws->head;
    ws->buffered -= frame->length - frame->offset;
    ws->queued--;
    ws->head = frame->next;
    if (!ws->head) ws->tail = NULL;
    ckfree(frame);
}

static void stop(WebSocket *ws) {
    cancelTimer(&ws->wake);
    cancelTimer(&ws->deadline);
#ifndef _WIN32
    if (ws->socket != CURL_SOCKET_BAD) Tcl_DeleteFileHandler(ws->socket);
#endif
    ws->socket = CURL_SOCKET_BAD;
    if (ws->multi && ws->easy) curl_multi_remove_handle(ws->multi, ws->easy);
    if (ws->easy) curl_easy_cleanup(ws->easy);
    if (ws->multi) curl_multi_cleanup(ws->multi);
    ws->easy = NULL;
    ws->multi = NULL;
    curl_slist_free_all(ws->headers);
    ws->headers = NULL;
    while (ws->head) dropFrame(ws);
    Tcl_DStringFree(&ws->message);
    Tcl_DStringFree(&ws->control);
}

static void destroy(ClientData data) {
    WebSocket *ws = data;
    stop(ws);
    if (ws->session) treq_LinkedListRemoveByItem(ws->session->websockets, ws);
    Tcl_FreeObject(ws->callback);
    Tcl_FreeObject(ws->error);
    Tcl_FreeObject(ws->protocols);
    Tcl_FreeObject(ws->peerClose);
    if (ws->utf8) Tcl_FreeEncoding(ws->utf8);
    ckfree(ws);
}

void treq_WebSocketSessionClear(treq_SessionType *session) {
    /* A command deletion trace may be what caused this session to be
     * destroyed. Detach first, even if Tcl is already deleting the command. */
    while (session->websockets) {
        WebSocket *ws = session->websockets->item;
        treq_LinkedListRemoveByItem(session->websockets, ws);
        ws->session = NULL;
        stop(ws);
        ws->state = CLOSED;
        Tcl_DeleteCommandFromToken(session->interp, ws->token);
    }
}

/* Only called at the end of an event turn, outside libcurl. The callback
 * may delete this command or its entire session, so never touch ws after it. */
static void notify(WebSocket *ws, const char *event, Tcl_Obj *value) {
    Tcl_Obj *args[] = {Tcl_NewObj(), Tcl_NewStringObj(event, -1), value};
    Tcl_GetCommandFullName(ws->interp, ws->token, args[0]);
    treq_ExecuteTclCallback(ws->interp, ws->callback, 3, args, 1);
}

static void fail(WebSocket *ws, const char *reason) {
    ws->error = Tcl_NewStringObj(reason, -1);
    Tcl_IncrRefCount(ws->error);
    ws->state = FAILED;
    stop(ws);
    notify(ws, "error", ws->error);
}

static void timedOut(ClientData data) {
    WebSocket *ws = data;
    ws->deadline = NULL;
    fail(ws, ws->state == CONNECTING ? "WebSocket upgrade timed out" : "WebSocket close timed out");
}

static void closed(WebSocket *ws) {
    ws->state = CLOSED;
    stop(ws);
    notify(ws, "close", ws->peerClose);
}

/* Tcl's internal UTF-8 represents NUL (and, with Tcl 8, supplementary
 * characters) differently from wire UTF-8. Decode only complete messages. */
static Tcl_Obj *decode(WebSocket *ws, const char *bytes, Tcl_Size length) {
    Tcl_DString text;
    Tcl_Obj *value = NULL;
#if TCL_MAJOR_VERSION >= 9
    if (Tcl_ExternalToUtfDStringEx(NULL, ws->utf8, bytes, length, TCL_ENCODING_PROFILE_STRICT,
                                 &text, NULL) == TCL_OK)
#else
    Tcl_ExternalToUtfDString(ws->utf8, bytes, length, &text);
    Tcl_DString check;
    Tcl_UtfToExternalDString(ws->utf8, Tcl_DStringValue(&text), Tcl_DStringLength(&text), &check);
    int valid = Tcl_DStringLength(&check) == length && !memcmp(Tcl_DStringValue(&check), bytes, length);
    Tcl_DStringFree(&check);
    if (valid)
#endif
        value = Tcl_NewStringObj(Tcl_DStringValue(&text), Tcl_DStringLength(&text));
    Tcl_DStringFree(&text);
    return value;
}

static int validCode(unsigned code) {
    return (code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006)
        || (code >= 3000 && code <= 4999);
}

static Tcl_Obj *closeInfo(WebSocket *ws, const char *bytes, size_t length) {
    unsigned code = 1005;
    Tcl_Obj *reason;
    if (length == 1) return NULL;
    if (length) {
        code = ((unsigned char)bytes[0] << 8) | (unsigned char)bytes[1];
        if (!validCode(code)) return NULL;
        reason = decode(ws, bytes + 2, length - 2);
        if (!reason) return NULL;
    } else {
        reason = Tcl_NewObj();
    }
    Tcl_Obj *info = Tcl_NewDictObj();
    Tcl_DictObjPut(NULL, info, Tcl_NewStringObj("code", -1), Tcl_NewIntObj(code));
    Tcl_DictObjPut(NULL, info, Tcl_NewStringObj("reason", -1), reason);
    Tcl_IncrRefCount(info);
    return info;
}

static const char *enqueue(WebSocket *ws, unsigned flags, const void *bytes, size_t length) {
    if (flags != CURLWS_CLOSE) {
        if (flags == CURLWS_PING && length > 125) return "WebSocket ping exceeds 125 bytes";
        if (length > ws->maxMessage) return "WebSocket message exceeds -max_message_size";
        /* The frame count bounds metadata even for zero-byte payloads. */
        if (ws->queued >= 4096 || length > ws->maxQueue - ws->buffered)
            return "WebSocket send queue full";
    }
    Frame *frame = attemptckalloc(sizeof(*frame) + length);
    if (!frame) return "cannot allocate WebSocket frame";
    frame->next = NULL;
    frame->length = length;
    frame->offset = 0;
    frame->flags = flags;
    if (length) memcpy(frame->bytes, bytes, length);
    if (ws->tail) ws->tail->next = frame;
    else ws->head = frame;
    ws->tail = frame;
    ws->buffered += length;
    ws->queued++;
    if (flags == CURLWS_CLOSE) {
        ws->state = CLOSING;
        ws->deadline = Tcl_CreateTimerHandler(ws->closeTimeout, timedOut, ws);
    }
    wakeAfter(ws, 0);
    return NULL;
}

#ifndef _WIN32
static void ready(ClientData data, int mask) {
    WebSocket *ws = data;
    UNUSED(mask);
    cancelTimer(&ws->wake);
    drive(ws);
}
#endif

static void waitForIO(WebSocket *ws) {
#ifdef _WIN32
    /* Tcl_CreateFileHandler isn't available for sockets on Windows. */
    wakeAfter(ws, 10);
#else
    Tcl_CreateFileHandler(ws->socket, TCL_READABLE | (ws->head ? TCL_WRITABLE : 0), ready, ws);
#endif
}

static struct curl_header *responseHeader(WebSocket *ws, const char *name, size_t index) {
    struct curl_header *header = NULL;
    if (curl_easy_header(ws->easy, name, index, CURLH_1XX | CURLH_HEADER, -1, &header) != CURLHE_OK)
        return NULL;
    return header;
}

static int hasToken(WebSocket *ws, const char *header, const char *token) {
    for (size_t i = 0;; ++i) {
        struct curl_header *h = responseHeader(ws, header, i);
        if (!h) return 0;
        const char *p = h->value;
        while (*p) {
            p += strspn(p, " \t,");
            size_t len = strcspn(p, " \t,");
            if (len == strlen(token) && curl_strnequal(p, token, len)) return 1;
            p += len;
        }
    }
}

static const char *handshake(WebSocket *ws) {
    int running, pending;
    CURLMcode result = curl_multi_perform(ws->multi, &running);
    if (result != CURLM_OK) return curl_multi_strerror(result);
    if (running) {
        /* Only the bounded upgrade polls. Live sockets use Tcl readiness. */
        wakeAfter(ws, 5);
        return NULL;
    }
    CURLMsg *done = curl_multi_info_read(ws->multi, &pending);
    if (!done || done->msg != CURLMSG_DONE) return "WebSocket upgrade failed";
    if (done->data.result != CURLE_OK)
        return ws->curlError[0] ? ws->curlError : curl_easy_strerror(done->data.result);
    if (curl_easy_getinfo(ws->easy, CURLINFO_ACTIVESOCKET, &ws->socket) != CURLE_OK ||
        ws->socket == CURL_SOCKET_BAD) return "WebSocket upgrade did not return a socket";

    /* A 101 alone is insufficient. Verify the peer's reply before allowing
     * the application to send any messages on this connection. */
    long status;
    if (curl_easy_getinfo(ws->easy, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK ||
        status != 101 || !hasToken(ws, "Upgrade", "websocket") ||
        !hasToken(ws, "Connection", "upgrade")) return "invalid WebSocket upgrade";
    struct curl_header *h = responseHeader(ws, "Sec-WebSocket-Accept", 0);
    if (!h || h->amount != 1 || strcmp(h->value, (char *)ws->accept))
        return "invalid Sec-WebSocket-Accept";
    if (responseHeader(ws, "Sec-WebSocket-Extensions", 0))
        return "server selected an unoffered WebSocket extension";

    const char *protocol = "";
    h = responseHeader(ws, "Sec-WebSocket-Protocol", 0);
    if (h) {
        Tcl_Obj **offered;
        Tcl_Size count;
        int found = 0;
        if (ws->protocols && h->amount == 1) {
            Tcl_ListObjGetElements(NULL, ws->protocols, &count, &offered);
            for (Tcl_Size i = 0; i < count; ++i) {
                if (!strcmp(Tcl_GetString(offered[i]), h->value)) found = 1;
            }
        }
        if (!found) return "server selected an unoffered WebSocket protocol";
        protocol = h->value;
    }
    Tcl_Obj *info = Tcl_NewDictObj();
    Tcl_DictObjPut(NULL, info, Tcl_NewStringObj("protocol", -1), Tcl_NewStringObj(protocol, -1));
    ws->state = OPEN;
    cancelTimer(&ws->deadline);
    wakeAfter(ws, 0);
    notify(ws, "open", info);
    return NULL;
}

/* Each turn is bounded and delivers at most one event. Resume immediately
 * after a message to consume any bytes already buffered by curl or TLS. */
static void drive(ClientData data) {
    WebSocket *ws = data;
    ws->wake = NULL;
    if (ws->state == CONNECTING) {
        const char *error = handshake(ws);
        if (error) fail(ws, error);
        return;
    }
    if (ws->socket == CURL_SOCKET_BAD) {
        closed(ws); /* cancelled during the upgrade */
        return;
    }
#ifndef _WIN32
    Tcl_DeleteFileHandler(ws->socket);
#endif
    for (int i = 0; ws->head && i < 32; ++i) {
        Frame *f = ws->head;
        size_t sent = 0;
        CURLcode rc = curl_ws_send(ws->easy, f->bytes + f->offset,
                                   f->length - f->offset, &sent, 0, f->flags);
        if (rc != CURLE_OK && rc != CURLE_AGAIN) {
            fail(ws, curl_easy_strerror(rc));
            return;
        }
        f->offset += sent;
        ws->buffered -= sent;
        if (rc == CURLE_AGAIN || f->offset < f->length) break;
        dropFrame(ws);
    }
    if (ws->peerClose) {
        if (ws->head) waitForIO(ws);
        else closed(ws);
        return;
    }

    for (int i = 0; i < 32; ++i) {
        unsigned char bytes[32768];
        size_t length;
#if LIBCURL_VERSION_NUM < 0x080200
        struct curl_ws_frame *meta;
#else
        const struct curl_ws_frame *meta;
#endif
        CURLcode rc = curl_ws_recv(ws->easy, bytes, sizeof(bytes), &length, &meta);
        if (rc == CURLE_AGAIN) {
            waitForIO(ws);
            return;
        }
        if (rc != CURLE_OK) {
            fail(ws, curl_easy_strerror(rc));
            return;
        }
        int flags = meta->flags;
        int control = flags & (CURLWS_PING | CURLWS_PONG | CURLWS_CLOSE);
        Tcl_DString *buffer = control ? &ws->control : &ws->message;
        size_t available = (control ? 125 : ws->maxMessage) - Tcl_DStringLength(buffer);
        if (length > available || meta->bytesleft > (curl_off_t)(available - length)) {
            fail(ws, control ? "WebSocket control frame exceeds 125 bytes" :
                               "WebSocket message exceeds -max_message_size");
            return;
        }
        Tcl_DStringAppend(buffer, (const char *)bytes, length);
        if (meta->bytesleft || (flags & CURLWS_CONT)) continue;

        size_t size = Tcl_DStringLength(buffer);
        const char *payload = Tcl_DStringValue(buffer);
        if (flags & CURLWS_CLOSE) {
            ws->peerClose = closeInfo(ws, payload, size);
            if (!ws->peerClose) {
                fail(ws, "invalid WebSocket close frame");
                return;
            }
            if (ws->state == OPEN) {
                const char *error = enqueue(ws, CURLWS_CLOSE, payload, size);
                if (error) fail(ws, error);
            } else if (ws->head) {
                wakeAfter(ws, 0);
            } else {
                closed(ws);
            }
            return;
        }
        if (flags & CURLWS_PING) {
            /* libcurl responds automatically. */
            Tcl_DStringFree(buffer);
            continue;
        }
        const char *event = (flags & CURLWS_PONG) ? "pong" : (flags & CURLWS_TEXT) ? "text" : "binary";
        Tcl_Obj *value = flags & CURLWS_TEXT ? decode(ws, payload, size)
            : Tcl_NewByteArrayObj((const unsigned char *)payload, size);
        Tcl_DStringFree(buffer);
        if (!value) {
            fail(ws, "invalid UTF-8 WebSocket message");
            return;
        }
        wakeAfter(ws, 0);
        notify(ws, event, value);
        return;
    }
    wakeAfter(ws, 0);
}

static int handleCmd(ClientData data, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[]) {
    WebSocket *ws = data;
    static const char *const methods[] = {"send", "ping", "close", "state", "error", "buffered_amount", "destroy", NULL};
    enum { SEND, PING, CLOSE, STATE, ERROR_MSG, BUFFERED, DESTROY };
    int index;
    if (objc < 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "command ?args?");
        return TCL_ERROR;
    }
    if (Tcl_GetIndexFromObj(interp, objv[1], methods, "command", TCL_EXACT, &index) != TCL_OK) return TCL_ERROR;
    if (index >= STATE && objc != 2) {
        Tcl_WrongNumArgs(interp, 2, objv, NULL);
        return TCL_ERROR;
    }

    const char *error = NULL;
    Tcl_Size length;
    switch (index) {
    case STATE:
        Tcl_SetObjResult(interp, Tcl_NewStringObj(states[ws->state], -1));
        break;
    case ERROR_MSG:
        if (ws->error) Tcl_SetObjResult(interp, ws->error);
        break;
    case BUFFERED:
        Tcl_SetObjResult(interp, Tcl_NewWideIntObj(ws->buffered));
        break;
    case DESTROY:
        Tcl_DeleteCommandFromToken(interp, ws->token);
        break;
    case CLOSE: {
        int code = 1000;
        unsigned char bytes[125];
        if (objc > 4) {
            Tcl_WrongNumArgs(interp, 2, objv, "?code ?reason??");
            return TCL_ERROR;
        }
        if (ws->state == CONNECTING) {
            cancelTimer(&ws->deadline);
            ws->state = CLOSING;
            ws->peerClose = closeInfo(ws, NULL, 0);
            wakeAfter(ws, 0);
            break;
        }
        if (ws->state != OPEN) break;
        if (objc > 2 && Tcl_GetIntFromObj(interp, objv[2], &code) != TCL_OK) return TCL_ERROR;
        if (!validCode(code)) {
            SetResult("invalid WebSocket close code");
            return TCL_ERROR;
        }
        bytes[0] = (unsigned char)(code >> 8);
        bytes[1] = (unsigned char)code;
        length = 0;
        if (objc == 4) {
            Tcl_DString reason;
            const char *str = Tcl_GetStringFromObj(objv[3], &length);
            Tcl_UtfToExternalDString(ws->utf8, str, length, &reason);
            length = Tcl_DStringLength(&reason);
            if (length <= 123) memcpy(bytes + 2, Tcl_DStringValue(&reason), length);
            Tcl_DStringFree(&reason);
            if (length > 123) {
                SetResult("WebSocket close reason exceeds 123 bytes");
                return TCL_ERROR;
            }
        }
        error = enqueue(ws, CURLWS_CLOSE, bytes, length + 2);
        break;
    }
    case PING:
    case SEND: {
        if (ws->state != OPEN) {
            SetResult("WebSocket is not open");
            return TCL_ERROR;
        }
        if (index == PING) {
            if (objc > 3) {
                Tcl_WrongNumArgs(interp, 2, objv, "?bytes?");
                return TCL_ERROR;
            }
            length = 0;
            unsigned char *bytes = objc == 3 ? Tcl_GetByteArrayFromObj(objv[2], &length) : NULL;
            error = enqueue(ws, CURLWS_PING, bytes, length);
        } else if (objc != 4) {
            Tcl_WrongNumArgs(interp, 2, objv, "text|binary data");
            return TCL_ERROR;
        } else if (!strcmp(Tcl_GetString(objv[2]), "text")) {
            Tcl_DString text;
            const char *str = Tcl_GetStringFromObj(objv[3], &length);
            Tcl_UtfToExternalDString(ws->utf8, str, length, &text);
            error = enqueue(ws, CURLWS_TEXT, Tcl_DStringValue(&text), Tcl_DStringLength(&text));
            Tcl_DStringFree(&text);
        } else if (!strcmp(Tcl_GetString(objv[2]), "binary")) {
            unsigned char *bytes = Tcl_GetByteArrayFromObj(objv[3], &length);
            error = enqueue(ws, CURLWS_BINARY, bytes, length);
        } else {
            error = "expected WebSocket message type text or binary";
        }
        break;
    }
    }
    if (error) {
        SetResult(error);
        return TCL_ERROR;
    }
    return TCL_OK;
}

static int tokenValid(const char *str) {
    return *str && !str[strspn(str, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'*+-.^_`|~")];
}

static int addHeader(WebSocket *ws, const char *name, const char *value) {
    Tcl_Obj *line = Tcl_ObjPrintf("%s: %s", name, value);
    struct curl_slist *headers = curl_slist_append(ws->headers, Tcl_GetString(line));
    Tcl_BounceRefCount(line);
    if (!headers) {
        Tcl_SetObjResult(ws->interp, Tcl_NewStringObj("cannot allocate WebSocket headers", -1));
        return TCL_ERROR;
    }
    ws->headers = headers;
    return TCL_OK;
}

static int setHeaders(WebSocket *ws, Tcl_Obj *headers) {
    Tcl_Interp *interp = ws->interp;
    if (headers) {
        Tcl_DictSearch search;
        Tcl_Obj *key, *value;
        int done;
        if (Tcl_DictObjFirst(interp, headers, &search, &key, &value, &done) != TCL_OK) return TCL_ERROR;
        for (; !done; Tcl_DictObjNext(&search, &key, &value, &done)) {
            const char *name = Tcl_GetString(key);
            const char *str = Tcl_GetString(value);
            if (!tokenValid(name) || strpbrk(str, "\r\n") || curl_strequal(name, "Upgrade")
                || curl_strequal(name, "Connection") || curl_strnequal(name, "Sec-WebSocket-", 14)) {
                Tcl_DictObjDone(&search);
                SetResult("invalid or reserved WebSocket request header");
                return TCL_ERROR;
            }
            if (addHeader(ws, name, str) != TCL_OK) {
                Tcl_DictObjDone(&search);
                return TCL_ERROR;
            }
        }
        Tcl_DictObjDone(&search);
    }
    if (ws->protocols) {
        Tcl_Size count;
        Tcl_Obj **tokens;
        if (Tcl_ListObjGetElements(interp, ws->protocols, &count, &tokens) != TCL_OK) return TCL_ERROR;
        Tcl_DString line;
        Tcl_DStringInit(&line);
        for (Tcl_Size i = 0; i < count; ++i) {
            const char *name = Tcl_GetString(tokens[i]);
            if (!tokenValid(name)) {
                Tcl_DStringFree(&line);
                SetResult("invalid WebSocket protocol name");
                return TCL_ERROR;
            }
            if (i) Tcl_DStringAppend(&line, ", ", 2);
            Tcl_DStringAppend(&line, name, -1);
        }
        int rc = count ? addHeader(ws, "Sec-WebSocket-Protocol", Tcl_DStringValue(&line)) : TCL_OK;
        Tcl_DStringFree(&line);
        if (rc != TCL_OK) return rc;
    }
    /* Supply the upgrade key ourselves so the expected RFC 6455 server
     * response can be computed without inspecting libcurl's debug output. */
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char nonce[16], challenge[24 + sizeof(guid)], digest[EVP_MAX_MD_SIZE];
    unsigned digestLength;
    if (RAND_bytes(nonce, sizeof(nonce)) != 1 ||
        EVP_EncodeBlock(challenge, nonce, sizeof(nonce)) != 24) {
        SetResult("failed to generate WebSocket key");
        return TCL_ERROR;
    }
    if (addHeader(ws, "Sec-WebSocket-Key", (char *)challenge) != TCL_OK) return TCL_ERROR;
    memcpy(challenge + 24, guid, sizeof(guid));
    if (!EVP_Digest(challenge, sizeof(challenge) - 1, digest, &digestLength, EVP_sha1(), NULL) ||
        digestLength != 20 || EVP_EncodeBlock(ws->accept, digest, digestLength) != 28) {
        SetResult("failed to calculate WebSocket handshake digest");
        return TCL_ERROR;
    }
    return TCL_OK;
}

static size_t discardBody(char *ptr, size_t size, size_t count, void *data) {
    UNUSED(ptr);
    UNUSED(data);
    return size * count;
}

static int configure(WebSocket *ws, int objc, Tcl_Obj *const objv[]) {
    Tcl_Interp *interp = ws->interp;
    treq_SessionType *session = ws->session;
    Tcl_Obj *headers = NULL, *callback = NULL, *protocols = NULL;
    Tcl_Obj *cafile = session ? session->cafile : NULL;
    int timeout = session && session->timeout_connect > 0 ? session->timeout_connect : 10000;
    int verifyHost = session && session->verify_host >= 0 ? session->verify_host : !session || session->verify != 0;
    int verifyPeer = session && session->verify_peer >= 0 ? session->verify_peer : !session || session->verify != 0;
    int messageSize = 64 * 1024 * 1024, queueSize = messageSize;
    ws->closeTimeout = 2000;
    for (int i = 2; i < objc; i += 2) {
        static const char *const names[] = {"-callback", "-headers", "-protocols", "-cafile", "-verify",
            "-timeout_connect", "-timeout_close", "-max_message_size", "-max_queue_size", NULL};
        int index;
        if (Tcl_GetIndexFromObj(interp, objv[i], names, "option", TCL_EXACT, &index) != TCL_OK) return TCL_ERROR;
        Tcl_Obj *value = objv[i + 1];
        switch (index) {
        case 0: callback = value; break;
        case 1: headers = value; break;
        case 2: protocols = value; break;
        case 3: cafile = value; break;
        case 4:
            if (Tcl_GetBooleanFromObj(interp, value, &verifyHost) != TCL_OK) return TCL_ERROR;
            verifyPeer = verifyHost;
            break;
        default: {
            int *limits[] = {&timeout, &ws->closeTimeout, &messageSize, &queueSize};
            int *limit = limits[index - 5];
            if (Tcl_GetIntFromObj(interp, value, limit) != TCL_OK) return TCL_ERROR;
            if (*limit <= 0) {
                Tcl_SetObjResult(interp, Tcl_ObjPrintf("%s must be positive", names[index]));
                return TCL_ERROR;
            }
        }
        }
    }

    Tcl_Size length;
    if (callback && Tcl_ListObjLength(interp, callback, &length) != TCL_OK) return TCL_ERROR;
    if (!callback || !length) {
        SetResult("WebSocket requires a non-empty -callback command prefix");
        return TCL_ERROR;
    }
    ws->callback = callback;
    Tcl_IncrRefCount(callback);
    ws->protocols = protocols;
    if (protocols) Tcl_IncrRefCount(protocols);
    ws->maxMessage = messageSize;
    ws->maxQueue = queueSize;
    if (session && session->headers) {
        if (headers && Tcl_DictObjSize(interp, headers, &length) != TCL_OK) return TCL_ERROR;
        headers = headers ? treq_MergeDicts(session->headers, headers, 1) : session->headers;
    }
    if (headers) Tcl_IncrRefCount(headers);
    int rc = setHeaders(ws, headers);
    if (headers) Tcl_DecrRefCount(headers);
    if (rc != TCL_OK) return TCL_ERROR;

    ws->utf8 = Tcl_GetEncoding(interp, "utf-8");
    ws->easy = curl_easy_init();
    /* CONNECT_ONLY handles must remain in their multi for the lifetime of
     * the connection. The HTTP pool removes requests on CURLMSG_DONE. */
    ws->multi = curl_multi_init();
    if (!ws->utf8 || !ws->easy || !ws->multi) {
        SetResult("failed to initialize WebSocket");
        return TCL_ERROR;
    }
#define SETOPT(option, value) do { \
    CURLcode code = curl_easy_setopt(ws->easy, option, value); \
    if (code != CURLE_OK) { \
        Tcl_SetObjResult(interp, Tcl_ObjPrintf("%s failed: %s", #option, curl_easy_strerror(code))); \
        return TCL_ERROR; \
    } \
} while (0)
    SETOPT(CURLOPT_NOSIGNAL, 1L);
    SETOPT(CURLOPT_URL, Tcl_GetString(objv[1]));
    SETOPT(CURLOPT_CONNECT_ONLY, 2L);
    SETOPT(CURLOPT_TIMEOUT_MS, (long)timeout);
    SETOPT(CURLOPT_ERRORBUFFER, ws->curlError);
    SETOPT(CURLOPT_WRITEFUNCTION, discardBody);
    SETOPT(CURLOPT_SSL_VERIFYHOST, verifyHost ? 2L : 0L);
    SETOPT(CURLOPT_SSL_VERIFYPEER, verifyPeer ? 1L : 0L);
    if (cafile) SETOPT(CURLOPT_CAINFO, Tcl_GetString(cafile));
    if (ws->headers) SETOPT(CURLOPT_HTTPHEADER, ws->headers);
    if (session) {
        SETOPT(CURLOPT_SHARE, session->curl_share);
        SETOPT(CURLOPT_COOKIEFILE, "");
        if (session->verify_status >= 0) SETOPT(CURLOPT_SSL_VERIFYSTATUS, (long)session->verify_status);
        treq_RequestAuthType *auth = session->auth;
        if (auth) {
            if (auth->username) SETOPT(CURLOPT_USERNAME, Tcl_GetString(auth->username));
            if (auth->password) SETOPT(CURLOPT_PASSWORD, Tcl_GetString(auth->password));
            if (auth->token) SETOPT(CURLOPT_XOAUTH2_BEARER, Tcl_GetString(auth->token));
            if (auth->aws_sigv4) SETOPT(CURLOPT_AWS_SIGV4, Tcl_GetString(auth->aws_sigv4));
            if (auth->scheme != -1) SETOPT(CURLOPT_HTTPAUTH, auth->scheme);
            else if (auth->token) SETOPT(CURLOPT_HTTPAUTH, CURLAUTH_BEARER | CURLAUTH_ONLY);
        }
    }
#undef SETOPT
    CURLMcode result = curl_multi_add_handle(ws->multi, ws->easy);
    if (result != CURLM_OK) {
        SetResult(curl_multi_strerror(result));
        return TCL_ERROR;
    }
    /* A peer can establish TCP and then withhold the HTTP 101 response. */
    ws->deadline = Tcl_CreateTimerHandler(timeout, timedOut, ws);
    return TCL_OK;
}

int treq_WebSocketCmd(ClientData data, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[]) {
    if (objc < 2 || objc % 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "url -callback commandPrefix ?option value ...?");
        return TCL_ERROR;
    }
    const char *url = Tcl_GetString(objv[1]);
    const char *scheme = curl_strnequal(url, "ws://", 5) ? "ws" :
                         curl_strnequal(url, "wss://", 6) ? "wss" : NULL;
    if (!scheme || strchr(url, '#')) {
        SetResult("expected a ws:// or wss:// URL without a fragment");
        return TCL_ERROR;
    }
    const char *const *p = curl_version_info(CURLVERSION_NOW)->protocols;
    while (*p && !curl_strequal(*p, scheme)) ++p;
    if (!*p) return unsupported(interp);

    WebSocket *ws = ckalloc(sizeof(*ws));
    memset(ws, 0, sizeof(*ws));
    ws->interp = interp;
    ws->session = data;
    ws->socket = CURL_SOCKET_BAD;
    Tcl_DStringInit(&ws->message);
    Tcl_DStringInit(&ws->control);
    if (configure(ws, objc, objv) != TCL_OK) {
        destroy(ws);
        return TCL_ERROR;
    }
    char name[96];
    snprintf(name, sizeof(name), "::trequests::websocket::handler%p", (void *)ws);
    ws->token = Tcl_CreateObjCommand(interp, name, handleCmd, ws, destroy);
    if (ws->session) {
        treq_LinkedListInsertNewItem(ws->session->websockets, ws);
    }
    wakeAfter(ws, 0);
    Tcl_SetObjResult(interp, Tcl_NewStringObj(name, -1));
    return TCL_OK;
}
#endif
