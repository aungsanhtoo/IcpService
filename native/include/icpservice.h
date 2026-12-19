/* icpservice.h - public C interface of icpservice.dll.
 *
 * Specification: Analysis Report Sections 7 (handles), 21.5 (one-line calls),
 * 22.3 (typed methods) and 5.1 (wire protocol). Design notes and open review
 * points: Doc/Phase1_C_API.md.
 *
 * Rules (report Section 7.1):
 *   - Every function returns icp_status (or nothing); the text of the last error is
 *     available from icp_last_error() on the same thread.
 *   - No exception ever leaves a function of this interface.
 *   - Strings are UTF-8 and NUL-terminated.
 *   - The side that allocates frees: buffers passed in are copied before the function
 *     returns; buffers returned by the DLL are released with icp_buffer_free.
 *   - Clients and servers may be used from several threads at once; handlers may run
 *     concurrently on DLL worker threads, never on the caller's thread.
 *   - Until v1.0 the interface may still change; from v1.0 functions are only appended
 *     and existing signatures never change.
 *
 * Three levels (report Section 21.2): applications use the language bindings
 * (level 3: icp_call / icp_serve underneath); level 2 objects use the handle
 * functions; this header is level 1, for binding authors and C users.
 */
#ifndef ICPSERVICE_H
#define ICPSERVICE_H

#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
  #ifdef ICP_BUILD
    #define ICP_API __declspec(dllexport)
  #else
    #define ICP_API __declspec(dllimport)
  #endif
#else
  #define ICP_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ======================================================================== */
/* Status codes, version, errors, logging                                    */
/* ======================================================================== */

typedef enum icp_status {
  ICP_OK               = 0,
  ICP_ERR_INVALID_ARG  = 1,   /* NULL handle, bad endpoint, oversize request ...      */
  ICP_ERR_TIMEOUT      = 2,   /* no answer within timeout_ms, or the chain's deadline  */
  ICP_ERR_NOT_FOUND    = 3,   /* unknown method or peer name                           */
  ICP_ERR_DISCONNECTED = 4,   /* connection refused or lost                            */
  ICP_ERR_REMOTE       = 5,   /* the handler reported an error; text in icp_last_error */
  ICP_ERR_PROTOCOL     = 6,   /* malformed frame, version or signature mismatch        */
  ICP_ERR_AUTH         = 7,   /* wrong auth token                                      */
  ICP_ERR_STATE        = 8,   /* wrong state, e.g. register after start               */
  ICP_ERR_BUSY         = 9,   /* server overloaded: too many requests waiting; retry  */
  ICP_ERR_CANCELLED    = 10,  /* the call was cancelled (icp_context_cancel, Phase 3)  */
  ICP_ERR_INTERNAL     = 99   /* unexpected failure inside the DLL                     */
} icp_status;

/* Library version, for example "0.1.0". Static string; never free it. */
ICP_API const char* icp_version(void);

/* Text of the last error on the calling thread, or "" if none. Valid until the next
   icp_* call on the same thread; never free it. */
ICP_API const char* icp_last_error(void);

typedef enum icp_log_level {
  ICP_LOG_DEBUG = 0, ICP_LOG_INFO = 1, ICP_LOG_WARN = 2, ICP_LOG_ERROR = 3
} icp_log_level;

/* Receives DLL log messages, from any thread. 'msg' is valid only during the call. */
typedef void (*icp_log_cb)(int level, const char* msg, void* user_data);

/* Route DLL logging to the host (NULL switches logging off, the default). Messages
   below min_level are dropped. */
ICP_API void icp_set_logger(icp_log_cb cb, int min_level, void* user_data);

/* Release a buffer returned by the DLL (icp_client_call). NULL is allowed. */
ICP_API void icp_buffer_free(uint8_t* buf);

/* ======================================================================== */
/* Server (level 2)                                                          */
/* ======================================================================== */

typedef struct icp_server icp_server;   /* opaque */
typedef struct icp_reply  icp_reply;    /* opaque; valid only inside the handler,
                                           unless deferred (icp_reply_defer) */

/* Handler for one method. 'req' is the request payload (MessagePack), owned by the
   DLL and valid only during the call. Write the result with icp_reply_set, or an
   error with icp_reply_error, then return ICP_OK. Returning anything else without a
   reply sends a generic error to the caller. Runs on a DLL worker thread. */
typedef int (*icp_handler)(const uint8_t* req, size_t req_len, icp_reply* reply,
                           void* user_data);

/* Create a server for an endpoint:
     "tcp://127.0.0.1:5555"   TCP (use 0.0.0.0 or an address to accept other PCs)
     "tcp://127.0.0.1:0"      TCP on a free port; read it with icp_server_endpoint
     "pipe://IcpService.Name" Windows named pipe \\.\pipe\IcpService.Name: this PC
                              only, and only the same Windows user may connect;
                              fails with ICP_ERR_INVALID_ARG on other systems
   auth_token: shared secret every client must present, or NULL / "" for none. */
ICP_API int icp_server_create(const char* endpoint, const char* auth_token,
                              icp_server** out);

/* Register a method before icp_server_start. user_data is passed to every call; the
   caller keeps it alive until icp_server_destroy. Registering a name twice fails. */
ICP_API int icp_server_register(icp_server* server, const char* method,
                                icp_handler fn, void* user_data);

/* Start listening and serving with worker_threads handler threads (0 = default, 2). */
ICP_API int icp_server_start(icp_server* server, int worker_threads);

/* Actual endpoint after start, e.g. with the port chosen for "tcp://...:0".
   Static for the server's lifetime; never free it. NULL if not started. */
ICP_API const char* icp_server_endpoint(icp_server* server);

/* Stop accepting, close connections, drop requests still queued and wait for running
   handlers (not for replies they deferred). Idempotent. Fails with ICP_ERR_STATE inside
   one of the server's handlers. */
ICP_API int icp_server_stop(icp_server* server);

/* Stop if needed and release the server. NULL is allowed. Inside one of the server's
   own handlers the release happens on a helper thread once that handler returns; the
   reply of that call may then be lost (the caller gets ICP_ERR_DISCONNECTED), because
   the connections close while the handler finishes. */
ICP_API void icp_server_destroy(icp_server* server);

/* Set the result payload (copied). Call at most once per handler invocation. */
ICP_API int icp_reply_set(icp_reply* reply, const uint8_t* data, size_t len);

/* Report an error to the caller, who receives ICP_ERR_REMOTE with this text
   (ICP_ERR_TIMEOUT when the deadline of the call chain caused it; see below). */
ICP_API int icp_reply_error(icp_reply* reply, const char* message);

/* Asynchronous handlers (Phase 3): inside a handler, take over the reply to finish it
   later, from any thread, then return ICP_OK at once; the worker thread is free for other
   requests meanwhile. *deferred receives a new handle; finish it exactly once with
   icp_reply_set or icp_reply_error, which send the reply and release the handle (do not
   use it afterwards). If icp_reply_set fails (reply too large), the handle stays valid:
   finish it with icp_reply_error. 'reply' itself must not be set after deferring.
   A deferred reply may outlive the server: after the connection closed or the server
   stopped, finishing it sends nothing. One-way calls may be deferred too; finishing them
   sends nothing. A handle that is never finished leaks and its caller times out. */
ICP_API int icp_reply_defer(icp_reply* reply, icp_reply** deferred);

/* ======================================================================== */
/* Client (level 2)                                                          */
/* ======================================================================== */

typedef struct icp_client icp_client;   /* opaque */

/* Connect to a server endpoint (see icp_server_create) within timeout_ms. If the
   connection closes later (server restart, network, missing heartbeats), the next call
   on the client connects again: icp_client_call within its timeout_ms, icp_client_notify
   within this timeout_ms. Calls that were waiting when it closed return
   ICP_ERR_DISCONNECTED and are not sent again.
   Timeouts (timeout_ms here, in icp_client_call and in icp_call): a negative value waits
   without limit; 0 does not wait, so the call fails with ICP_ERR_TIMEOUT unless it can
   complete at once. */
ICP_API int icp_client_connect(const char* endpoint, const char* auth_token,
                               int timeout_ms, icp_client** out);

/* Blocking call. On ICP_OK, *resp receives the result payload, released by the
   caller with icp_buffer_free (*resp may be NULL when *resp_len is 0). Only the
   calling thread waits; other threads may call on the same client at the same time. */
ICP_API int icp_client_call(icp_client* client, const char* method,
                            const uint8_t* req, size_t req_len,
                            uint8_t** resp, size_t* resp_len, int timeout_ms);

/* Receives a result. 'data' is owned by the DLL and valid only until the callback
   returns: copy it. On error, status is not ICP_OK, data is NULL and the error text
   is available from icp_last_error() inside the callback. */
typedef void (*icp_result_cb)(int status, const uint8_t* data, size_t len,
                              void* user_data);

/* Asynchronous call (Phase 3): returns at once; on_result (required) receives the
   result later. If this function returns ICP_OK, on_result runs exactly once: with the
   reply, with ICP_ERR_TIMEOUT after timeout_ms, or with ICP_ERR_DISCONNECTED when the
   connection drops or the client is destroyed, possibly after icp_client_destroy
   returned. If it returns an error, on_result never runs.
   on_result runs on a DLL callback thread, never on the calling thread and never on an
   I/O thread: it may call icp_* functions, blocking ones included, but a long callback
   delays the results of other asynchronous calls. */
ICP_API int icp_client_call_async(icp_client* client, const char* method,
                                  const uint8_t* req, size_t req_len, int timeout_ms,
                                  icp_result_cb on_result, void* user_data);

/* One-way call: no reply, no error from the handler. Returns once the request is
   queued for sending. */
ICP_API int icp_client_notify(icp_client* client, const char* method,
                              const uint8_t* req, size_t req_len);

/* Close the connection; calls still waiting return ICP_ERR_DISCONNECTED. NULL is
   allowed. */
ICP_API void icp_client_destroy(icp_client* client);

/* Heartbeats (Phase 3). Every connection opened after this call (icp_client_connect,
   and the connections of icp_call) checks that its server is alive: when it has received
   nothing, or sent nothing, for interval_ms, it sends a heartbeat, which the server
   answers. When it has received nothing at all for timeout_ms, it closes the connection,
   and calls still waiting on it return ICP_ERR_DISCONNECTED at once, without waiting for
   their own timeout. The server closes a connection after the same silence from its
   client. The next call on a closed connection opens a new one; a call is never sent
   again by itself, since the request may already have run.
   Defaults: interval_ms 1000, timeout_ms 3000. 0 for both turns heartbeats off;
   otherwise 0 < interval_ms < timeout_ms, or ICP_ERR_INVALID_ARG. Connections that are
   already open keep their settings. */
ICP_API int icp_set_heartbeat(int interval_ms, int timeout_ms);

/* ======================================================================== */
/* One-line calls (level 3, report Section 21.5)                             */
/* ======================================================================== */

/* Call a method by peer. 'peer' is an endpoint ("tcp://pc-b:5555") or, after
   icp_configure, a peer name ("pc-b"). Connections are opened on first use, kept in
   a process-wide pool (one per peer) and reopened by the next call after a failure.
   A call that fails because its connection dropped is not repeated: it returns
   ICP_ERR_DISCONNECTED, since the request may already have run.
   timeout_ms covers connecting and the call; negative waits without limit.
   Blocking: on_result runs on the calling thread before icp_call returns, so the
   caller never frees anything. on_result may be NULL. Returns the same status that
   on_result received. Pool connections send no auth token before Phase 5. */
ICP_API int icp_call(const char* peer, const char* method,
                     const uint8_t* req, size_t req_len, int timeout_ms,
                     icp_result_cb on_result, void* user_data);

/* Asynchronous icp_call (Phase 3): returns at once; on_result (required) receives the
   result as described for icp_client_call_async. timeout_ms covers connecting and the
   call. A peer without an open connection is connected on a DLL callback thread. */
ICP_API int icp_call_async(const char* peer, const char* method,
                           const uint8_t* req, size_t req_len, int timeout_ms,
                           icp_result_cb on_result, void* user_data);

/* Register a handler on the process-wide default server. */
ICP_API int icp_serve(const char* method, icp_handler fn, void* user_data);

/* Start the default server on an endpoint, after or between icp_serve calls.
   Methods registered later are served immediately. Once per process; a failed listen
   may be retried. The default server requires no auth token before Phase 5: listen on
   127.0.0.1, or use icp_server_create with a token to accept other PCs. */
ICP_API int icp_listen(const char* endpoint, int worker_threads);

/* Actual endpoint of the default server, e.g. with the port chosen for
   "tcp://127.0.0.1:0". NULL before icp_listen. Never free it. */
ICP_API const char* icp_listen_endpoint(void);

/* Load peer names, addresses and auth tokens from a configuration file (optional).
   Not implemented before Phase 5 (network): returns ICP_ERR_STATE until then. */
ICP_API int icp_configure(const char* config_path);

/* Controlled stop of the default server and the connection pool. One-line calls and
   asynchronous calls after it fail with ICP_ERR_STATE. Asynchronous calls still running
   complete first (pool calls with ICP_ERR_DISCONNECTED); call it after destroying your
   clients, and not from a result callback. It does not run by itself at process exit: the
   system ends the threads then, which is safe. Call it before unloading the DLL
   (FreeLibrary / dlclose), whose threads would otherwise keep running. */
ICP_API void icp_shutdown(void);

/* ======================================================================== */
/* Typed methods: in, out and in/out parameters (report Section 22.3)        */
/* ======================================================================== */

typedef enum icp_param_dir {
  ICP_DIR_IN = 0, ICP_DIR_OUT = 1, ICP_DIR_INOUT = 2
} icp_param_dir;

typedef enum icp_pass_mode {
  ICP_PASS_VALUE         = 0,   /* serialized copy (default)                    */
  ICP_PASS_REMOTE_REF    = 1,   /* object stays on the server (Phase 3)         */
  ICP_PASS_SHARED_BUFFER = 2,   /* shared memory, same PC only (Phase 7)        */
  ICP_PASS_CALLBACK      = 3    /* callback into the caller (Phase 3)           */
} icp_pass_mode;

typedef enum icp_type {
  ICP_T_VOID = 0, ICP_T_BOOL = 1, ICP_T_I32 = 2, ICP_T_I64 = 3, ICP_T_U64 = 4,
  ICP_T_F64 = 5, ICP_T_STRING = 6, ICP_T_BYTES = 7, ICP_T_ARRAY = 8, ICP_T_MAP = 9,
  ICP_T_STRUCT = 10, ICP_T_OBJECT = 11
} icp_type;

/* One parameter or the result of a typed method. The enum fields are int32_t, so the
   layout does not depend on how a compiler sizes enums; they hold icp_type,
   icp_param_dir and icp_pass_mode values.

   type_text is the complete wire type, required for ICP_T_ARRAY and ICP_T_MAP and
   optional otherwise (it must then agree with type and type_name):
     bool  i32  i64  u64  f64  string  bytes      scalars
     array<T>                                     T: any type except void
     map<K,V>                                     K: bool, i32, i64, u64 or string
     struct:Name  object:Name                     a named struct or remote object
   for example "array<map<string,array<f64>>>" or "array<struct:MoveResult>". Spaces are
   ignored. The whole type is part of the signature hash, so caller and server must
   agree on element, key and value types, not only on "array" or "map". */
typedef struct icp_param_desc {
  const char* name;        /* "gain"                                          */
  int32_t     type;        /* icp_type: ICP_T_F64                             */
  const char* type_name;   /* struct or object name, e.g. "Session", or NULL  */
  const char* type_text;   /* full wire type, e.g. "array<f64>", or NULL      */
  int32_t     dir;         /* icp_param_dir: in, out or in/out                */
  int32_t     pass;        /* icp_pass_mode: ICP_PASS_VALUE in Phase 1        */
  int32_t     optional;    /* may be omitted by older callers (last only)     */
} icp_param_desc;

/* struct_size identifies the layout of this struct and of the icp_param_desc entries
   it points to: set it to sizeof(icp_method_desc). Later versions of the DLL read the
   layouts of earlier versions by this size. */
typedef struct icp_method_desc {
  uint32_t              struct_size;   /* sizeof(icp_method_desc), for ABI checks */
  const char*           method;        /* "Measure"                               */
  uint32_t              version;       /* method version, starting at 1           */
  const icp_param_desc* params;
  size_t                param_count;
  icp_param_desc        result;        /* return value (dir ignored)              */
} icp_method_desc;

/* Signature hash of a method description (report Section 22.4): computed from the
   method name, version and the ordered parameter list with their full types (see
   icp_param_desc). Callers put it in the request as "sig"; the server rejects a call
   whose hash differs. */
ICP_API int icp_method_signature(const icp_method_desc* desc, uint64_t* out_hash);

/* Register a typed method. The DLL copies 'desc'. Requests must be the MessagePack
   map { "sig": hash, "a": [in and in/out values] }; the DLL checks the hash and the
   argument count before calling fn, which replies { "r": result, "o": [in/out and
   out values] }. */
ICP_API int icp_server_register_typed(icp_server* server, const icp_method_desc* desc,
                                      icp_handler fn, void* user_data);

/* Typed registration on the process-wide default server. */
ICP_API int icp_serve_typed(const icp_method_desc* desc, icp_handler fn,
                            void* user_data);

/* ---- call chaining (Phase 3) ----------------------------------------------------

   A handler that calls other methods makes a call chain: A calls B, B's handler calls C.
   Each call carries a context: a trace ID made by the first call and kept by every
   call after it, the time left (the deadline), and its depth in the chain (hop).
   - While a handler runs, its thread is in the chain of its request, and every call it
     makes from that thread continues the chain: same trace ID, hop + 1, and a timeout
     cut to the time left. A call when no time is left fails at once with
     ICP_ERR_TIMEOUT; a server does not start a request whose deadline has passed.
   - When the deadline passes, the first caller gets ICP_ERR_TIMEOUT, whichever process
     noticed first: a handler's error is sent as ICP_ERR_TIMEOUT (with its text and
     chain) when its request's deadline has passed, or when it passes on the error of a
     call that the deadline ended. A call that fails on its own, shorter timeout while
     the chain still has time stays ICP_ERR_REMOTE at the caller.
   - A call deeper than 8 hops fails with ICP_ERR_STATE (loop protection).
   - The result callback of an asynchronous call runs in the chain of the code that
     started the call.
   - When a handler fails with the exact error text of a call it made, the caller sees
     every method the error came through: "Inspect <- Detect: model not loaded" (with
     the arrow U+2190 in UTF-8).
   Code that continues on another thread (a callback of its own, C# await, Python
   asyncio) takes the context with icp_context_get and sets it on that thread with
   icp_context_set before it calls on. */
typedef struct icp_context icp_context;   /* opaque */

/* The call chain of this thread, or NULL when it is not handling a call. Release it
   with icp_context_free. */
ICP_API icp_context* icp_context_get(void);

/* Makes 'context' the call chain of this thread (the DLL keeps its own reference);
   NULL leaves the chain. Restore the previous context when done. */
ICP_API void icp_context_set(const icp_context* context);

/* Releases a context from icp_context_get. NULL is allowed. */
ICP_API void icp_context_free(icp_context* context);

/* Describes 'context', or the call chain of this thread when it is NULL: its trace ID
   (copied into trace, cut to trace_size - 1 bytes and NUL-terminated; 17 bytes hold the
   IDs the DLL makes), the time left (*remaining_ms, -1 without a deadline) and its hop
   (0 in the handler of a call made outside any handler, 1 one call deeper, ...).
   Every output pointer may be NULL. Returns ICP_ERR_STATE when context is NULL and the
   thread is not handling a call. */
ICP_API int icp_context_info(const icp_context* context, char* trace, size_t trace_size,
                             int* remaining_ms, int* hop);

/* ---- cancellation (Phase 3) -----------------------------------------------------

   A context can be cancelled. Every call still waiting in it then returns
   ICP_ERR_CANCELLED at once (an asynchronous call: its callback gets it), later calls in
   it fail with ICP_ERR_CANCELLED, and each server that runs one of its requests hears
   of it: the request's own context is cancelled there, and so on down the chain.
   Nothing is stopped by force: a handler sees the cancel with icp_context_cancelled or
   icp_context_on_cancel and stops itself; whatever it replies afterwards is dropped.
   A handler's context is also cancelled when its deadline passes, when its caller's
   connection closes, and when its server stops. A request cancelled while it waits for
   a worker never runs.
   To cancel calls, make a context with icp_context_create, set it with icp_context_set
   around the calls, and cancel it with icp_context_cancel. */

/* A new context to cancel calls with; release it with icp_context_free. On a thread that
   is handling a call it continues that call chain and is cancelled with it; otherwise it
   starts a chain. timeout_ms (negative: none) sets a deadline for every call made in it,
   no later than the chain's own. NULL only when out of memory. */
ICP_API icp_context* icp_context_create(int timeout_ms);

/* Cancels 'context', or the chain of this thread when it is NULL (a handler cancelling
   the calls it made). Idempotent. ICP_ERR_STATE when context is NULL and the thread is
   not handling a call. */
ICP_API int icp_context_cancel(const icp_context* context);

/* 1 when 'context' (NULL: this thread's chain) was cancelled or its deadline has passed,
   else 0; 0 when context is NULL and the thread is not handling a call. */
ICP_API int icp_context_cancelled(const icp_context* context);

/* Called exactly once on a DLL callback thread: with cancelled = 1 when the context is
   cancelled (at once if it already is), or with cancelled = 0 when it ends first: a
   handler's context when its reply has been sent, a context from icp_context_create
   when its last reference is freed. With a deadline, the context is cancelled when the
   deadline passes. */
typedef void (*icp_cancel_cb)(int cancelled, void* user_data);

/* Registers on_cancel (required) for 'context', or for the chain of this thread when it
   is NULL. ICP_ERR_STATE when context is NULL and the thread is not handling a call. */
ICP_API int icp_context_on_cancel(const icp_context* context, icp_cancel_cb on_cancel,
                                  void* user_data);

/* ---- remote objects (Phase 3) ------------------------------------------------------

   A handler can return an object that stays in the server: it exports the object with
   icp_object_export on the reply that carries the object's ID. The caller then calls
   methods on that object: a call to the method "#<id>.<name>" (the ID as 16 lowercase hex
   digits, e.g. "#00a1b2c3d4e5f607.Grab") goes to the object's handler with <name>. Every
   call function works for objects (blocking, asynchronous, one-way, chains, cancel). A
   one-way call of "#<id>.~" releases the object. A call on an object that no longer
   exists fails with ICP_ERR_NOT_FOUND.

   Leases: an object is leased to the client that made the call, identified by its
   connection pool (an icp_client handle, or the process's one-line calls) across
   reconnects. While that client has a connection open, its objects live; when its last
   connection closes, a grace period starts (icp_server_set_object_grace, default 10 s)
   and a reconnect within it keeps them. Otherwise they are freed. Only the client
   holding the lease can release an object; anyone who knows the ID may call it.

   on_free runs exactly once, after the last call on the object has finished: when the
   object is released, revoked, its lease ends, or its server stops; on a worker thread,
   or on the thread that stops the server. Calls on one object may run at the same time:
   the object must be thread-safe, like a handler. */

/* Runs a call on an exported object: 'method' is the name after "#<id>.". As a handler:
   reply with icp_reply_set or icp_reply_error, or defer the reply. */
typedef int (*icp_object_handler)(void* object, const char* method, const uint8_t* req, size_t req_len,
                                  icp_reply* reply);
typedef void (*icp_object_free)(void* object);

/* Exports 'object' (any pointer; NULL allowed) through 'reply', a handler's reply or a
   deferred one, and stores its ID in *id_out; put the ID into the reply. handler and
   id_out are required; on_free may be NULL. If the reply ends in an error, or the call
   wanted no reply, the objects exported through it are freed again. On error the object
   stays the caller's: ICP_ERR_STATE when the reply was already sent or the server is
   stopping. */
ICP_API int icp_object_export(icp_reply* reply, void* object, icp_object_handler handler, icp_object_free on_free,
                              uint64_t* id_out);

/* Frees an exported object now, whoever holds its lease (e.g. its device was unplugged):
   later calls fail with ICP_ERR_NOT_FOUND; on_free runs once the running calls on it have
   finished. ICP_ERR_NOT_FOUND if the server has no such object. */
ICP_API int icp_server_revoke(icp_server* server, uint64_t id);

/* How long a client's objects outlive its last connection (default 10000 ms); 0: freed
   when it closes. For connections closing after the call. */
ICP_API int icp_server_set_object_grace(icp_server* server, int grace_ms);

/* The number of objects the server holds (for leak checks); -1 if server is NULL. */
ICP_API int icp_server_object_count(const icp_server* server);

/* ---- events (Phase 4) -------------------------------------------------------------

   A server publishes events on a topic; every client handle subscribed to that topic
   receives them, in the order published. Events are one-way: a client that is not
   connected misses them. Topics are names like methods: 1 to 255 bytes, no NUL.

   A slow subscriber never blocks the publisher: the server keeps at most 1000 events (or
   16 MB) waiting for each connection, and the client at most as many waiting for its
   callbacks. Beyond that the oldest waiting event is dropped, and the next event of the
   same topic reports how many were dropped before it. */

/* An event of a subscribed topic. Runs on the client handle's event thread, one event at
   a time, in order. data is valid during the call only. dropped: events of this topic
   lost before this one (0 normally). It may call icp_client_unsubscribe, but must not
   wait for other events. */
typedef void (*icp_event_cb)(const char* topic, const uint8_t* data, size_t len, uint64_t dropped,
                             void* user_data);

/* Sends data (any bytes; MessagePack in the bindings) to every client subscribed to
   'topic'. Never waits for subscribers. ICP_ERR_STATE if the server is not running,
   ICP_ERR_INVALID_ARG for a bad topic or data larger than the payload limit. */
ICP_API int icp_server_publish(icp_server* server, const char* topic, const uint8_t* data, size_t len);

/* Receives the events of 'topic' from the server 'client' is connected to, calling
   callback for each. Returns once the server confirmed the subscription. If the
   connection closes, the client connects again and subscribes again by itself (events
   published meanwhile are lost). ICP_ERR_STATE if already subscribed to the topic. */
ICP_API int icp_client_subscribe(icp_client* client, const char* topic, icp_event_cb callback, void* user_data);

/* Stops the events of 'topic'. When it returns the callback no longer runs (unless it is
   called from that callback). icp_client_destroy unsubscribes from every topic the same
   way. ICP_ERR_NOT_FOUND if not subscribed. */
ICP_API int icp_client_unsubscribe(icp_client* client, const char* topic);

/* ---- pipe access (Phase 4) ------------------------------------------------------------ */

/* Before icp_server_start: also admit these accounts to a pipe:// server, besides the
   server's own user and SYSTEM (the default). 'accounts': user or group names separated by
   ';' ("BUILTIN\\Users;CONTOSO\\svc-icp"; string SIDs such as "S-1-5-32-545" too). They
   may connect as clients but cannot create instances of the pipe, so they cannot pose as
   the server. Or a complete DACL in SDDL, starting with "D:", which replaces the default
   (the caller is then responsible for it). NULL or "": the default again. Names are
   resolved now. The auth token, if any, is still required.
   ICP_ERR_INVALID_ARG for an unknown account or invalid SDDL, for a tcp:// server, or off
   Windows; ICP_ERR_STATE once started. */
ICP_API int icp_server_set_pipe_access(icp_server* server, const char* accounts);

/* ---- TLS (Phase 5) -------------------------------------------------------------------

   tls://host:port endpoints are TCP with TLS 1.3: encrypted, and both sides prove who they
   are with a certificate signed by a private CA (tools/icpcert.py makes them). There is no
   fallback to plain TCP or older TLS versions. Each side checks the other's certificate:
   signed by the CA, not expired, not on the revocation list (when one is given), and its name:
   - a server admits clients whose certificate carries one of 'peers' (NULL: any certificate
     of the CA); others get ICP_ERR_AUTH;
   - a client accepts a server whose certificate carries one of 'peers' (NULL: the host of
     the endpoint, a DNS name or IP address); otherwise the connect fails with ICP_ERR_AUTH.
   A certificate's names are its DNS names and IP addresses (subject alternative names), or
   its common name when it has no DNS names. The files are read when the configuration is
   set; set it again to take a renewed certificate or a new revocation list for later
   connections. An auth token, if set, is still required on top. */
typedef struct icp_tls_config {
  uint32_t    struct_size;    /* sizeof(icp_tls_config), for ABI checks                     */
  const char* ca_file;        /* PEM: the CA certificate(s) that sign the peers (required)  */
  const char* cert_file;      /* PEM: this side's certificate, then intermediates (required) */
  const char* key_file;       /* PEM: its private key (required)                            */
  const char* key_password;   /* the key's password, or NULL when it is not encrypted       */
  const char* crl_file;       /* PEM: revocation list(s) of the CA, or NULL                 */
  const char* peers;          /* peer names separated by ';', or NULL (see above)           */
} icp_tls_config;

/* Before icp_server_start: makes a tls:// server use 'config' (copied). Starting a tls://
   server without it fails with ICP_ERR_INVALID_ARG. ICP_ERR_INVALID_ARG for a server that is
   not tls://, or a file that cannot be used (the message names it); ICP_ERR_STATE once
   started. */
ICP_API int icp_server_set_tls(icp_server* server, const icp_tls_config* config);

/* icp_client_connect for a tls:// endpoint, with this side's certificate in 'config'
   (copied; used again for reconnects). ICP_ERR_AUTH when the server's certificate is not
   accepted, or the server refuses this one. */
ICP_API int icp_client_connect_tls(const char* endpoint, const icp_tls_config* config, const char* auth_token,
                                   int timeout_ms, icp_client** out);

/* The process's certificate for the one-line calls: icp_call and icp_call_async to tls://
   peers (each server is checked against the host of its endpoint), for connections opened
   after the call; and a later icp_listen on a tls:// endpoint (admitting the clients named
   in 'peers', or any certificate of the CA). NULL removes it. */
ICP_API int icp_set_tls(const icp_tls_config* config);

/* ---- callers and permissions (Phase 5) ------------------------------------------

   A handler can ask who called: the verified name of its direct caller is the name in
   the caller's certificate over tls:// (its first DNS name, else IP address, else common
   name), the caller's Windows account over pipe:// ("PC1\alice"), and empty over tcp://,
   which has no verified callers.
   A server can limit who may call a method. A method without a rule stays open to every
   client that connects (with the right token, certificate or pipe access), as in 1.0; a
   caller a rule does not admit gets ICP_ERR_AUTH, and the handler does not run.
   Refused connections, denied calls, connects and disconnects are logged as audit lines
   (icp_set_logger): "audit: denied peer=10.0.0.5:51234 caller=pc-b method=Move
   reason="..."", refusals and denials at ICP_LOG_WARN, the rest at ICP_LOG_INFO. Payloads
   are never logged. */

/* The verified name of the direct caller of 'context', or of the call this thread is
   handling when context is NULL, copied into caller; and the first caller of its call
   chain into origin, as the callers in between report it (for logs and diagnostics: only
   as trustworthy as those servers, so never base a decision on it). Either output may be
   NULL; a name that does not fit (512 bytes hold any) gives ICP_ERR_INVALID_ARG and an
   empty string, never a shortened name. ICP_ERR_STATE when context is NULL and the
   thread is not handling a call. */
ICP_API int icp_context_caller(const icp_context* context, char* caller, size_t caller_size, char* origin,
                               size_t origin_size);

/* Who may call the methods matching 'method': a method name, a prefix ending in '*'
   ("Motion.*"), or "*" for every method without a more specific rule (an exact name comes
   first, then the longest prefix). 'names' is a comma-separated list of verified caller
   names, compared without case ("pc-a, pc-b", "PC1\alice"); "*" admits any caller with a
   verified name (any certificate of the CA, any pipe client), "" admits nobody; NULL
   removes the rule. May be called at any time; applies to requests that arrive
   afterwards. Remote objects and event topics have no rules in 1.1. */
ICP_API int icp_server_allow(icp_server* server, const char* method, const char* names);

/* icp_server_allow for the default server (icp_listen), before or after it starts. */
ICP_API int icp_allow(const char* method, const char* names);

/* Non-zero: plain tcp:// to or on an address that is not loopback is refused, process-
   wide, with ICP_ERR_INVALID_ARG: servers at start, clients and one-line calls at connect.
   tls://, pipe:// and tcp:// on 127.0.0.1 or ::1 are not affected. Without it such a server
   logs a warning (ICP_LOG_WARN). Applies to servers started and connections opened
   afterwards. */
ICP_API int icp_set_require_tls(int on);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ICPSERVICE_H */
