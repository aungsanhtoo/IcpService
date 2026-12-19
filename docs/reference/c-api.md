# C API reference (`icpservice.h`, version 1.0)

The C interface of the native library: `icpservice.dll` on Windows, `libicpservice.so` on
Linux. The C++ wrapper (`icp.hpp`) and the C# and Python bindings are built on it. Most
programs use a binding (see the [user guide](../guide/README.md)); this page is for C users and
binding authors.

**Rules for every function**

- A function returns an `icp_status` (`int`) or nothing. On an error, `icp_last_error()` gives
  its text, on the same thread, until the next `icp_*` call there.
- No exception ever leaves a function.
- Strings are UTF-8 and NUL-terminated.
- The side that allocates frees: a buffer you pass in is copied before the function returns,
  and a buffer the library returns is released with `icp_buffer_free`.
- Clients and servers may be used from several threads at once. Handlers run on library worker
  threads, never on the caller's thread.
- From 1.0 on, functions are only appended: no signature, struct layout, status code or
  documented behaviour changes within 1.x.

**Timeouts** are in milliseconds: a negative value waits without limit, and 0 does not wait.
A call with 0 fails with `ICP_ERR_TIMEOUT` unless it can complete at once.

**Payloads** are bytes. The bindings put MessagePack values in them: a plain call's request is
an array of the arguments, and its reply is the result. Typed methods use the format described
under [`icp_server_register_typed`](#icp_server_register_typed).

## Status codes

| Code | Value | Meaning |
|---|---|---|
| `ICP_OK` | 0 | Success |
| `ICP_ERR_INVALID_ARG` | 1 | NULL handle, bad endpoint or topic, request too large ... |
| `ICP_ERR_TIMEOUT` | 2 | No answer within the timeout, or the call chain's deadline passed |
| `ICP_ERR_NOT_FOUND` | 3 | Unknown method, peer name, object or subscription |
| `ICP_ERR_DISCONNECTED` | 4 | Connection refused or lost (a call is never sent twice) |
| `ICP_ERR_REMOTE` | 5 | The handler reported an error; its text is in `icp_last_error()` |
| `ICP_ERR_PROTOCOL` | 6 | Malformed frame, version or signature mismatch |
| `ICP_ERR_AUTH` | 7 | Wrong auth token |
| `ICP_ERR_STATE` | 8 | Wrong state: register after start, a call 8 hops deep ... |
| `ICP_ERR_BUSY` | 9 | Server overloaded: too many requests waiting; retry later |
| `ICP_ERR_CANCELLED` | 10 | The call was cancelled (`icp_context_cancel`) |
| `ICP_ERR_INTERNAL` | 99 | Unexpected failure inside the library |

## Version, errors, logging, buffers

### icp_version

```c
const char* icp_version(void);
```

The library's version, for example `"1.0.0"`. A static string: never free it.

### icp_last_error

```c
const char* icp_last_error(void);
```

The text of the last error on the calling thread, or `""`. It stays valid until the next
`icp_*` call on the same thread. Never free it.

### icp_set_logger

```c
typedef void (*icp_log_cb)(int level, const char* msg, void* user_data);
void icp_set_logger(icp_log_cb cb, int min_level, void* user_data);
```

Routes the library's log messages to `cb`, from any thread. Messages below `min_level`
(`ICP_LOG_DEBUG` 0, `ICP_LOG_INFO` 1, `ICP_LOG_WARN` 2, `ICP_LOG_ERROR` 3) are dropped. `msg` is
valid only during the call. Passing `NULL` switches logging off, which is the default.

### icp_buffer_free

```c
void icp_buffer_free(uint8_t* buf);
```

Releases a buffer returned by the library (`icp_client_call`). `NULL` is allowed.

## Servers

A server listens on one endpoint and runs a handler for each request. These are the endpoints:

| Endpoint | Meaning |
|---|---|
| `tcp://127.0.0.1:5555` | TCP on this PC only. Use `0.0.0.0` or an address to accept other PCs, with a token |
| `tcp://127.0.0.1:0` | A free port, chosen at start: read it with `icp_server_endpoint` |
| `tls://pc-b:5555` | TCP with TLS 1.3 and certificates on both sides (1.1): set them with `icp_server_set_tls` |
| `pipe://Name` | Windows named pipe `\\.\pipe\Name`: this PC only, the server's own user and SYSTEM (more with `icp_server_set_pipe_access`). `ICP_ERR_INVALID_ARG` on other systems |

### icp_server_create

```c
int icp_server_create(const char* endpoint, const char* auth_token, icp_server** out);
```

Creates a server for `endpoint`. `auth_token` is a shared secret that every client must
present, or `NULL`/`""` for none. Nothing listens before `icp_server_start`.

### icp_server_register

```c
typedef int (*icp_handler)(const uint8_t* req, size_t req_len, icp_reply* reply, void* user_data);
int icp_server_register(icp_server* server, const char* method, icp_handler fn, void* user_data);
```

Registers a handler for `method` before `icp_server_start`; registering a name twice fails. The
handler runs on a worker thread. `req` is valid only during the call. The handler writes the
result with `icp_reply_set`, or an error with `icp_reply_error`, or defers the reply, and then
returns `ICP_OK`. If it returns anything else without replying, the caller gets a generic error.
Keep `user_data` alive until `icp_server_destroy`.

### icp_server_start

```c
int icp_server_start(icp_server* server, int worker_threads);
```

Starts listening, with `worker_threads` handler threads (0: the default, 2). Fails with
`ICP_ERR_INVALID_ARG` when the endpoint is in use, and with `ICP_ERR_STATE` when the server was
already started or stopped.

### icp_server_endpoint

```c
const char* icp_server_endpoint(icp_server* server);
```

The actual endpoint after start, with the chosen port for `:0`, or `NULL` before start. It
stays valid for the server's lifetime. Never free it.

### icp_server_stop

```c
int icp_server_stop(icp_server* server);
```

Stops accepting, closes the connections, drops the requests still waiting, and waits for
running handlers (not for replies they deferred). Idempotent. Fails with `ICP_ERR_STATE` inside
one of the server's own handlers. A stopped server cannot be started again.

### icp_server_destroy

```c
void icp_server_destroy(icp_server* server);
```

Stops the server if needed and releases it. `NULL` is allowed. Inside one of the server's own
handlers, the release happens on a helper thread once that handler returns. The reply of that
call may then be lost: its caller gets `ICP_ERR_DISCONNECTED`.

### icp_reply_set

```c
int icp_reply_set(icp_reply* reply, const uint8_t* data, size_t len);
```

Sets the result payload, which is copied. Call it at most once per request.

### icp_reply_error

```c
int icp_reply_error(icp_reply* reply, const char* message);
```

Reports an error to the caller, who gets `ICP_ERR_REMOTE` with `message`, or `ICP_ERR_TIMEOUT`
when the call chain's deadline caused it (see [call chains](#call-chains)).

### icp_reply_defer

```c
int icp_reply_defer(icp_reply* reply, icp_reply** deferred);
```

Takes over the reply so it can be finished later, from any thread. The handler then returns
`ICP_OK` at once, and its worker is free for other requests meanwhile. Finish `*deferred`
exactly once, with `icp_reply_set` or `icp_reply_error`. That sends the reply and releases the
handle. If `icp_reply_set` fails because the reply is too large, the handle stays valid: finish
it with `icp_reply_error`. A deferred reply may outlive its connection or server, in which case
finishing it sends nothing. A deferred reply that is never finished leaks, and its caller times
out.

### icp_server_set_pipe_access

```c
int icp_server_set_pipe_access(icp_server* server, const char* accounts);
```

Before `icp_server_start`, for a `pipe://` server: admits more accounts besides the server's
own user and SYSTEM (the default). `accounts` takes one of two forms:

- **Names or SIDs separated by `;`**, for example `"BUILTIN\\Users;CONTOSO\\svc-icp"` or
  `"S-1-5-32-545"`. These accounts may connect as clients, but they cannot create instances of
  the pipe, so they cannot pose as the server.
- **A complete DACL in SDDL**, starting with `"D:"`. It replaces the default, and you are then
  responsible for it.

`NULL` or `""` restores the default. Names are resolved at once, and a token, if set, is still
required. Fails with `ICP_ERR_INVALID_ARG` for an unknown account, invalid SDDL, a `tcp://`
server, or off Windows, and with `ICP_ERR_STATE` once the server has started.

## Clients

A client handle is one connection to one server. It reconnects by itself: the next call after a
lost connection connects again. A call that was waiting when the connection closed gets
`ICP_ERR_DISCONNECTED` and is never sent again, since it may already have run.

### icp_client_connect

```c
int icp_client_connect(const char* endpoint, const char* auth_token, int timeout_ms, icp_client** out);
```

Connects to `endpoint` within `timeout_ms`, presenting `auth_token` (`NULL` for none). Fails
with `ICP_ERR_DISCONNECTED` when nothing listens there, and with `ICP_ERR_AUTH` for a wrong token.
Later reconnects use `timeout_ms` for `icp_client_notify` and each call's own timeout for calls.

### icp_client_call

```c
int icp_client_call(icp_client* client, const char* method, const uint8_t* req, size_t req_len,
                    uint8_t** resp, size_t* resp_len, int timeout_ms);
```

A blocking call. On `ICP_OK`, `*resp` receives the result payload. Release it with
`icp_buffer_free`; it may be `NULL` when `*resp_len` is 0. Only the calling thread waits: other
threads may call on the same client at the same time.

### icp_client_call_async

```c
typedef void (*icp_result_cb)(int status, const uint8_t* data, size_t len, void* user_data);
int icp_client_call_async(icp_client* client, const char* method, const uint8_t* req, size_t req_len,
                          int timeout_ms, icp_result_cb on_result, void* user_data);
```

Returns at once. If it returns `ICP_OK`, `on_result` (required) runs exactly once: with the
reply, with `ICP_ERR_TIMEOUT`, or with `ICP_ERR_DISCONNECTED` when the connection drops or the
client is destroyed, possibly after `icp_client_destroy` returned. If it returns an error,
`on_result` never runs.

`on_result` runs on a library callback thread, never on the caller's thread and never on an I/O
thread. It may call `icp_*` functions, including blocking ones, but a long callback delays the
results of other asynchronous calls. `data` is valid only during the callback. On an error, the
text is in `icp_last_error()` inside the callback.

### icp_client_notify

```c
int icp_client_notify(icp_client* client, const char* method, const uint8_t* req, size_t req_len);
```

A one-way call: no reply, and no error from the handler. It returns once the request is queued
for sending.

### icp_client_subscribe

```c
typedef void (*icp_event_cb)(const char* topic, const uint8_t* data, size_t len, uint64_t dropped,
                             void* user_data);
int icp_client_subscribe(icp_client* client, const char* topic, icp_event_cb callback, void* user_data);
```

Receives the events that the client's server publishes on `topic` (see
[`icp_server_publish`](#icp_server_publish)). It returns once the server has confirmed the
subscription. If the connection closes, the client reconnects and subscribes again by itself;
events published in between are lost.

`callback` runs on the client handle's event thread, one event at a time, in order. `data` is
valid only during the call. `dropped` is the number of events of this topic lost before this one
because the subscriber was too slow (0 normally). The callback may call `icp_client_unsubscribe`
and make calls, but must not wait for other events. Fails with `ICP_ERR_STATE` when the client is
already subscribed to the topic, and with `ICP_ERR_INVALID_ARG` for a bad topic.

### icp_client_unsubscribe

```c
int icp_client_unsubscribe(icp_client* client, const char* topic);
```

Stops the events of `topic`. Once it returns, the callback no longer runs (unless it is called
from that callback), so its `user_data` may be freed. Fails with `ICP_ERR_NOT_FOUND` when the
client is not subscribed to the topic.

### icp_client_destroy

```c
void icp_client_destroy(icp_client* client);
```

Closes the connection, and calls still waiting get `ICP_ERR_DISCONNECTED`. It also unsubscribes
from every topic, the same way as `icp_client_unsubscribe`. `NULL` is allowed.

### icp_set_heartbeat

```c
int icp_set_heartbeat(int interval_ms, int timeout_ms);
```

For connections opened after the call. A connection that has received nothing, or sent nothing,
for `interval_ms` sends a heartbeat, which the server answers. When it has received nothing at
all for `timeout_ms`, it closes, and its waiting calls get `ICP_ERR_DISCONNECTED` at once. The
server closes a connection after the same silence from its client.

The defaults are 1000 and 3000. Pass 0 and 0 to turn heartbeats off; otherwise
`0 < interval_ms < timeout_ms` is required, or the call fails with `ICP_ERR_INVALID_ARG`.

## One-line calls and the default server

These need no handles. Connections are kept in a process-wide pool, one per peer, opened on first
use and reopened by the next call after a failure.

### icp_call

```c
int icp_call(const char* peer, const char* method, const uint8_t* req, size_t req_len, int timeout_ms,
             icp_result_cb on_result, void* user_data);
```

A blocking call through the pool. `peer` is an endpoint. `timeout_ms` covers connecting and the
call. `on_result` (may be `NULL`) runs on the calling thread before `icp_call` returns, so the
caller never frees anything. Returns the status that `on_result` received. A call whose connection
dropped is not repeated: it returns `ICP_ERR_DISCONNECTED`. Pool connections send no auth token
(the default server takes none).

### icp_call_async

```c
int icp_call_async(const char* peer, const char* method, const uint8_t* req, size_t req_len, int timeout_ms,
                   icp_result_cb on_result, void* user_data);
```

The asynchronous `icp_call`. It returns at once, and `on_result` (required) runs as described
for [`icp_client_call_async`](#icp_client_call_async). A peer without an open connection is
connected on a callback thread.

### icp_serve

```c
int icp_serve(const char* method, icp_handler fn, void* user_data);
```

Registers a handler on the process-wide default server, before or after `icp_listen`.

### icp_listen

```c
int icp_listen(const char* endpoint, int worker_threads);
```

Starts the default server, once per process; a failed listen may be retried. Methods registered
later are served at once. The default server takes no token, so listen on `127.0.0.1`, or use
`icp_server_create` with a token to accept other PCs.

### icp_listen_endpoint

```c
const char* icp_listen_endpoint(void);
```

The default server's actual endpoint, or `NULL` before `icp_listen`. Never free it.

### icp_configure

```c
int icp_configure(const char* config_path);
```

Reserved for peer names, addresses and tokens from a configuration file (network release). In
1.0 it returns `ICP_ERR_STATE`.

### icp_shutdown

```c
void icp_shutdown(void);
```

A controlled stop of the default server and the connection pool. Later one-line and
asynchronous calls fail with `ICP_ERR_STATE`. Asynchronous calls still running complete first;
pool calls get `ICP_ERR_DISCONNECTED`. Call it after destroying your clients, and not from a
result callback. It does not run at process exit, where the system ends the threads, which is
safe. Call it before unloading the library (`FreeLibrary`/`dlclose`).

## Typed methods

A typed method declares its parameters, and each parameter is in, out or in/out. Caller and
server compute the same signature hash from the description, and the server rejects a call whose
hash differs. Old and new versions of a method can therefore be served side by side, and a
mismatch fails clearly instead of misreading arguments.

```c
typedef struct icp_param_desc {
  const char* name;        /* "gain" */
  int32_t     type;        /* icp_type: ICP_T_VOID, BOOL, I32, I64, U64, F64, STRING, BYTES,
                              ARRAY, MAP, STRUCT, OBJECT */
  const char* type_name;   /* struct or object name, or NULL */
  const char* type_text;   /* full wire type, e.g. "array<f64>"; required for arrays and maps */
  int32_t     dir;         /* ICP_DIR_IN, ICP_DIR_OUT, ICP_DIR_INOUT */
  int32_t     pass;        /* ICP_PASS_VALUE */
  int32_t     optional;    /* the last parameters may be omitted by older callers */
} icp_param_desc;

typedef struct icp_method_desc {
  uint32_t              struct_size;   /* sizeof(icp_method_desc) */
  const char*           method;        /* "Measure" */
  uint32_t              version;       /* from 1 */
  const icp_param_desc* params;
  size_t                param_count;
  icp_param_desc        result;
} icp_method_desc;
```

The wire types are `bool`, `i32`, `i64`, `u64`, `f64`, `string` and `bytes`, plus
`array<T>`, `map<K,V>` (K: `bool`, `i32`, `i64`, `u64` or `string`), `struct:Name` and
`object:Name`, for example `array<map<string,array<f64>>>`.

### icp_method_signature

```c
int icp_method_signature(const icp_method_desc* desc, uint64_t* out_hash);
```

The signature hash of a description, computed from its name, version, and the ordered
parameters with their full types. A caller puts it in its request as `"sig"`.

### icp_server_register_typed

```c
int icp_server_register_typed(icp_server* server, const icp_method_desc* desc, icp_handler fn, void* user_data);
```

Registers a typed method; the library copies `desc`. Requests must be the MessagePack map
`{"sig": hash, "a": [in and in/out values]}`. The library checks the hash and the argument count
before calling `fn`, which replies `{"r": result, "o": [in/out and out values]}`.

### icp_serve_typed

```c
int icp_serve_typed(const icp_method_desc* desc, icp_handler fn, void* user_data);
```

`icp_server_register_typed` on the process-wide default server.

## Call chains

A handler that calls other methods makes a call chain: A calls B, and B's handler calls C. Each
call carries a context with three parts:

- **A trace ID**, made by the first call and kept by every call after it.
- **The time left** before the chain's deadline.
- **The hop**, the call's depth in the chain.

How a chain behaves:

- **Calls continue the chain.** While a handler runs, its thread is in the chain of its request.
  Every call it makes from that thread continues the chain: the same trace ID, the hop plus 1,
  and a timeout cut to the time left.
- **No time left:** a call made then fails at once with `ICP_ERR_TIMEOUT`, and a server does not
  start a request whose deadline has passed.
- **The deadline:** when it passes, the first caller gets `ICP_ERR_TIMEOUT`, whichever process
  noticed first. A call that fails on its own shorter timeout, while the chain still has time,
  stays `ICP_ERR_REMOTE`.
- **Loop protection:** a call deeper than 8 hops fails with `ICP_ERR_STATE`.
- **Error origin:** when a handler fails with the exact error text of a call it made, the caller
  sees every method the error came through, for example `Inspect ← Detect: model not loaded`.

Code that continues on another thread takes the context with `icp_context_get`, and sets it on
that thread with `icp_context_set` before calling on.

### icp_context_get

```c
icp_context* icp_context_get(void);
```

The call chain of this thread, or `NULL` when the thread is not handling a call. Release it with
`icp_context_free`.

### icp_context_set

```c
void icp_context_set(const icp_context* context);
```

Makes `context` the call chain of this thread; the library keeps its own reference. `NULL`
leaves the chain. Restore the previous context when done.

### icp_context_free

```c
void icp_context_free(icp_context* context);
```

Releases a context from `icp_context_get` or `icp_context_create`. `NULL` is allowed.

### icp_context_info

```c
int icp_context_info(const icp_context* context, char* trace, size_t trace_size, int* remaining_ms, int* hop);
```

Describes `context`, or this thread's chain when `context` is `NULL`. The trace ID is copied into
`trace`, cut to `trace_size - 1` bytes and NUL-terminated; 17 bytes hold the IDs the library
makes. `*remaining_ms` receives the time left (-1 without a deadline), and `*hop` the hop (0 in
the handler of a call made outside any handler). Every output pointer may be `NULL`. Fails with
`ICP_ERR_STATE` when `context` is `NULL` and the thread is not handling a call.

## Cancellation

A context can be cancelled, with these effects:

- **The caller's side:** every call still waiting in the context returns `ICP_ERR_CANCELLED` at
  once (an asynchronous call's callback gets it), and later calls in it fail with
  `ICP_ERR_CANCELLED`.
- **The servers:** each server running one of its requests hears of the cancel. The request's
  own context is cancelled there, and so on down the chain.
- **Nothing is stopped by force.** A handler sees the cancel through `icp_context_cancelled` or
  `icp_context_on_cancel` and stops itself; anything it replies afterwards is dropped.

A handler's context is also cancelled when its deadline passes, when its caller's connection
closes, and when its server stops. A request cancelled while it waits for a worker never runs.

### icp_context_create

```c
icp_context* icp_context_create(int timeout_ms);
```

A new context to cancel calls with. On a thread that is handling a call, it continues that chain
and is cancelled with it; otherwise it starts a chain. `timeout_ms` (negative: none) sets a
deadline for every call made in it, no later than the chain's own. Set it with
`icp_context_set` around the calls, and release it with `icp_context_free`. Returns `NULL` only
when out of memory.

### icp_context_cancel

```c
int icp_context_cancel(const icp_context* context);
```

Cancels `context`, or this thread's chain when it is `NULL` (a handler cancelling the calls it
made). Idempotent. Fails with `ICP_ERR_STATE` when `context` is `NULL` and the thread is not
handling a call.

### icp_context_cancelled

```c
int icp_context_cancelled(const icp_context* context);
```

1 when `context` (`NULL`: this thread's chain) was cancelled or its deadline has passed, else 0.
Also 0 when `context` is `NULL` and the thread is not handling a call.

### icp_context_on_cancel

```c
typedef void (*icp_cancel_cb)(int cancelled, void* user_data);
int icp_context_on_cancel(const icp_context* context, icp_cancel_cb on_cancel, void* user_data);
```

Registers `on_cancel` for `context`, or for this thread's chain when it is `NULL`. It runs
exactly once, on a callback thread, with one of two values:

- **1** when the context is cancelled, which includes its deadline passing. It runs at once if
  the context is already cancelled.
- **0** when the context ends first: a handler's context when its reply has been sent, a created
  context when its last reference is freed.

Fails with `ICP_ERR_STATE` when `context` is `NULL` and the thread is not handling a call.

## Remote objects

A handler can return an object that stays in the server. It exports the object on the reply
that carries the object's ID. The caller then calls the method `"#<id>.<name>"`, with the ID as
16 lowercase hex digits (for example `"#00a1b2c3d4e5f607.Grab"`). That call goes to the object's
handler, with `<name>`. Every call function works for objects. A one-way call of `"#<id>.~"`
releases the object, and a call on an object that no longer exists fails with
`ICP_ERR_NOT_FOUND`.

**Leases.** An object is leased to the client that made the call: an `icp_client` handle, or the
process's one-line calls. The lease holds across reconnects:

- While that client has a connection open, its objects live.
- When its last connection closes, a grace period starts (default 10 s). A reconnect within it
  keeps the objects; otherwise they are freed.
- Only the client holding the lease can release an object, but anyone who knows the ID may call
  it.

`on_free` runs exactly once, after the last call on the object has finished: when the object is
released, revoked, its lease ends, or its server stops. Calls on one object may run at the same
time, so the object must be thread-safe, like a handler.

### icp_object_export

```c
typedef int (*icp_object_handler)(void* object, const char* method, const uint8_t* req, size_t req_len,
                                  icp_reply* reply);
typedef void (*icp_object_free)(void* object);
int icp_object_export(icp_reply* reply, void* object, icp_object_handler handler, icp_object_free on_free,
                      uint64_t* id_out);
```

Exports `object` (any pointer; `NULL` allowed) through `reply`, which may be a handler's reply or
a deferred one, and stores its ID in `*id_out`. Put the ID into the reply. `handler` and `id_out`
are required; `on_free` may be `NULL`. If the reply ends in an error, or the call wanted no
reply, the objects exported through it are freed again. On an error the object stays yours:
`ICP_ERR_STATE` when the reply was already sent or the server is stopping.

### icp_server_revoke

```c
int icp_server_revoke(icp_server* server, uint64_t id);
```

Frees an exported object now, whoever holds its lease, for example because its device was
unplugged. Later calls fail with `ICP_ERR_NOT_FOUND`, and `on_free` runs once the running calls
on it have finished. Fails with `ICP_ERR_NOT_FOUND` when the server has no such object.

### icp_server_set_object_grace

```c
int icp_server_set_object_grace(icp_server* server, int grace_ms);
```

How long a client's objects outlive its last connection (default 10000 ms; 0 frees them when it
closes). Applies to connections that close after the call.

### icp_server_object_count

```c
int icp_server_object_count(const icp_server* server);
```

The number of objects the server holds, for leak checks; -1 when `server` is `NULL`.

## TLS

`tls://host:port` endpoints (version 1.1) are TCP with TLS 1.3: encrypted, and both sides prove
who they are with a certificate signed by a private CA (`tools/icpcert.py` makes them). There is
no fallback to plain TCP or older TLS versions. Each side checks the other's certificate: signed
by the CA, not expired, not on the revocation list when one is given, and its name:

- **A server** admits clients whose certificate carries one of `peers` (`NULL`: any certificate
  of the CA). Others get `ICP_ERR_AUTH`.
- **A client** accepts a server whose certificate carries one of `peers` (`NULL`: the host of the
  endpoint, a DNS name or IP address). Otherwise the connect fails with `ICP_ERR_AUTH`.

A certificate's names are its DNS names and IP addresses (subject alternative names), or its
common name when it has no DNS names. The files are read when the configuration is set; set it
again to take a renewed certificate or a new revocation list for later connections. An auth
token, if set, is still required on top.

```c
typedef struct icp_tls_config {
  uint32_t    struct_size;    /* sizeof(icp_tls_config) */
  const char* ca_file;        /* PEM: the CA certificate(s) that sign the peers (required) */
  const char* cert_file;      /* PEM: this side's certificate, then intermediates (required) */
  const char* key_file;       /* PEM: its private key (required) */
  const char* key_password;   /* the key's password, or NULL */
  const char* crl_file;       /* PEM: revocation list(s) of the CA, or NULL */
  const char* peers;          /* peer names separated by ';', or NULL */
} icp_tls_config;
```

### icp_server_set_tls

```c
int icp_server_set_tls(icp_server* server, const icp_tls_config* config);
```

Before `icp_server_start`: makes a `tls://` server use `config`, which is copied. Starting a
`tls://` server without it fails with `ICP_ERR_INVALID_ARG`. Fails with `ICP_ERR_INVALID_ARG`
for a server that is not `tls://` or a file that cannot be used (the message names it), and with
`ICP_ERR_STATE` once the server has started.

### icp_client_connect_tls

```c
int icp_client_connect_tls(const char* endpoint, const icp_tls_config* config, const char* auth_token,
                           int timeout_ms, icp_client** out);
```

`icp_client_connect` for a `tls://` endpoint, with this side's certificate in `config`. It is
copied and used again for reconnects. Fails with `ICP_ERR_AUTH` when the server's certificate is
not accepted or the server refuses this one; `icp_client_connect` on a `tls://` endpoint fails
with `ICP_ERR_INVALID_ARG`.

### icp_set_tls

```c
int icp_set_tls(const icp_tls_config* config);
```

The process's certificate for the one-line calls: `icp_call` and `icp_call_async` to `tls://`
peers, for connections opened after the call (each server is checked against the host of its
endpoint), and a later `icp_listen` on a `tls://` endpoint (admitting the clients named in
`peers`, or any certificate of the CA). `NULL` removes it.

## Callers and permissions

Since version 1.1 a handler can ask who called, and a server can limit who may call a method.

**The caller's name** is verified by the connection: the name in the caller's certificate over
`tls://` (its first DNS name, else IP address, else common name), the caller's Windows account
over `pipe://` (`PC1\alice`, read once per connection), and empty over `tcp://`, which has no
verified callers. Each request also carries its chain's **origin**, the first caller of the
chain, as the servers in between report it. It is for logs and diagnostics: it is only as
trustworthy as those servers, so permissions never use it.

**Permissions** are rules on method names. A method without a rule stays open to every client
that connects (with the right token, certificate or pipe access), as in 1.0. A caller that a rule
does not admit gets `ICP_ERR_AUTH`, for example "caller 'pc-b' may not call 'Move'", and the
handler does not run; a notification to such a method is dropped. Remote objects and event
topics have no rules in 1.1.

**The audit log** goes to the logger (`icp_set_logger`), one line per event, with fields left out
when empty:

```text
audit: connect peer=tls://10.0.0.5:51234 caller=pc-b
audit: denied peer=tls://10.0.0.5:51234 caller=pc-b method=Move reason="caller 'pc-b' may not call 'Move'"
audit: refused peer=tls://10.0.0.9:40112 reason="TLS handshake failed: ..."
audit: disconnect peer=tls://10.0.0.5:51234 caller=pc-b
```

Refusals (`refused`) and denied calls (`denied`) are logged at `ICP_LOG_WARN`, connects and
disconnects at `ICP_LOG_INFO`. A value with spaces or quotes is quoted. Payloads are never
logged.

### icp_context_caller

```c
int icp_context_caller(const icp_context* context, char* caller, size_t caller_size, char* origin,
                       size_t origin_size);
```

Copies the verified name of the direct caller of `context` (or of the call this thread is
handling, when `context` is `NULL`) into `caller`, and the chain's origin into `origin`. Either
output may be `NULL`. A name that does not fit gives `ICP_ERR_INVALID_ARG` and an empty string,
never a shortened name; 512 bytes hold any name. Fails with `ICP_ERR_STATE` when `context` is
`NULL` and the thread is not handling a call. A context made outside any chain
(`icp_context_create`) has an empty caller.

### icp_server_allow

```c
int icp_server_allow(icp_server* server, const char* method, const char* names);
```

Sets who may call the methods matching `method`:

| `method` | Matches |
|---|---|
| `"Move"` | that method |
| `"Motion.*"` | every method starting with `Motion.` |
| `"*"` | every method without a more specific rule |

An exact name comes first, then the longest prefix, so `"*"` with a list of names makes every
other method closed by default. `names` is a comma-separated list of verified caller names,
compared without case (`"pc-a, pc-b"`, `"PC1\alice"`); `"*"` admits any caller with a verified
name (any certificate of the CA, any pipe client), `""` admits nobody, and `NULL` removes the
rule. May be called at any time, before or after start; it applies to requests that arrive
afterwards. Fails with `ICP_ERR_INVALID_ARG` for an empty pattern, a `*` that does not end it,
a pattern starting with `#`, or one longer than 1024 bytes.

### icp_allow

```c
int icp_allow(const char* method, const char* names);
```

`icp_server_allow` for the default server (`icp_listen`), before or after it starts.

### icp_set_require_tls

```c
int icp_set_require_tls(int on);
```

Non-zero: plain `tcp://` to or on an address that is not loopback is refused in this process with
`ICP_ERR_INVALID_ARG`: servers at start, clients and one-line calls at connect. `tls://`,
`pipe://` and `tcp://` on `127.0.0.1` or `::1` are not affected. Without it, such a server logs a
warning. Applies to servers started and connections opened afterwards.

## Events

### icp_server_publish

```c
int icp_server_publish(icp_server* server, const char* topic, const uint8_t* data, size_t len);
```

Sends `data` to every client subscribed to `topic`, in the order published; it never waits for
subscribers. Topics are names like methods: 1 to 255 bytes, with no NUL.

A slow subscriber never blocks the publisher. The server keeps at most 1000 events (or 16 MB)
waiting for each connection, and the client keeps as many waiting for its callbacks. Beyond
that, the oldest waiting event is dropped, and the next event of the same topic reports how many
were dropped before it. A client that is not connected misses events.

Fails with `ICP_ERR_STATE` when the server is not running, and with `ICP_ERR_INVALID_ARG` for a
bad topic or data larger than the payload limit. Subscribing:
[`icp_client_subscribe`](#icp_client_subscribe).
