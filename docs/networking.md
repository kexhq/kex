# Networking

Kex keeps networking outside the prelude. Import only the protocol modules a
program uses:

```kex
using URI
using Net.IP
using Net.DNS
using Net.Socket
using Net.HTTP
using Net.HTTP.WebSocket
```

The BEAM backend provides the real networking implementations described here.
The tree-walking interpreter keeps pure values—URI, IP, headers, routing and
retry policy logic—available, but real I/O returns a typed
`UnsupportedBackend` error. Ask the module when a program can run on several
backends: `Net.Socket.TLS.module.supported?`, `Net.Socket.TCP.module.supports?(:connect)`
(see "Module info" in docs/modules.md).

All network failures use `NetError`. Match its stable `kind` and `operation`
fields rather than backend diagnostic text. HTTP 4xx and 5xx statuses are
ordinary successful HTTP exchanges, not transport errors. Handles are opaque,
safe to pass between Kex processes, explicitly closeable, and idempotent to
close.

## URI, addresses, and headers

URI parsing is strict and ASCII-only. Unicode input crosses an explicit IRI
boundary:

```kex
using URI

let base = URL.parse("https://Example.COM:443/api/").try
let reference = URI.parse("../people?q=Ada%20Lovelace").try
IO.printLine(base.resolve(reference).try.normalize.string)

let iri = URI.fromIRI("https://münich.example/straße").try
IO.printLine(iri.host.try.ascii) # xn--mnich-kva.example
```

Generic query encoding uses `%20`; form encoding uses `+`. Both preserve entry
order and duplicates. `Headers` also preserves order, duplicates, and original
name spelling while lookup is case-insensitive. Invalid names, control bytes,
ports, statuses, IP addresses, CIDRs, and DNS names are rejected at their
validated constructors.

## TCP, UDP, Unix streams, and TLS

TCP and Unix streams are byte-oriented. Bounded chunk reads retain unread bytes
for the next operation; exact and line reads return typed limit, timeout, EOF,
or closed-handle errors.

Every connection, listener and socket is held by a process of its own,
owned by the process that opened it: linked to it, and closed when it ends,
as an Erlang port is. A connection `accept` returns belongs to the caller of
`accept`. The handles are `Linkable`: `connection.link`, `.monitor`,
`.alive?`, and `.process` for the process itself, to put under a supervisor.
The WebSocket client's connection and a running HTTP server are owned the same
way.

```kex
using Net.Socket

let endpoint = TCP.Endpoint.host("example.com", Net.Port.from(80).try)
let connection = TCP.connect(endpoint, TCP.ConnectOptions {
  connectTimeout: 10.second,
  noDelay?: true,
  keepAlive?: true
}).try
connection.sendAll("GET / HTTP/1.0\r\nHost: example.com\r\n\r\n".to(Binary).try).try
let statusLine = connection.receiveLine(8192, 30.second).try.to(String).try
IO.printLine(statusLine)
connection.close
```

Listening on port zero asks the operating system for an ephemeral port;
`listener.localAddress.try` reports the assigned endpoint. UDP preserves
datagram boundaries. If an incoming datagram exceeds `receiveFrom`'s limit, it
is consumed and returned as a typed `Limit` error—never silently truncated.
UDP bind policy is explicit: `UDP.BindOptions` controls broadcast permission,
multicast TTL and loopback, and the per-receive timeout. IPv4 multicast groups
are joined and left with an explicit local interface; attempting to join a
unicast group returns `UnsupportedOption`.

```kex
let socket = UDP.bind(
  UDP.Endpoint.any(Net.Port.from(5353).try),
  UDP.BindOptions {
    broadcast?: true,
    multicastTtl: 4,
    receiveTimeout: 2.second
  }
).try
socket.joinMulticast(
  Net.IP.Address.parse("239.255.0.1").try,
  Net.IP.Address.parse("0.0.0.0").try
).try
```

Unix addresses must be nonempty absolute filesystem paths. Listening never
removes an existing path implicitly; closing a listener unlinks the path that
listener successfully created.

```kex
let address = Unix.Address.path("/tmp/my-service.sock").try
let listener = Unix.listen(address, Unix.ListenOptions {
  removeStale?: true,
  acceptTimeout: 2.second,
  receiveTimeout: 100.millisecond
}).try
```

`removeStale?` removes only an existing filesystem socket. Regular files,
directories, and other path types are preserved and return `UnsupportedOption`.

Direct TLS clients enable TLS 1.2 and 1.3. Certificate and hostname
verification use system trust by default; disabling verification requires
`ClientConfig { verify?: false }`. The current TLS API is a client byte-stream
subset; server identities, TCP-to-TLS upgrade, mTLS, and negotiated-session
inspection remain design work tracked in [net-plan.md](net-plan.md).

## DNS

An explicit resolver is a process, a `Server<Resolver>`, holding a bounded
positive and negative cache. A lookup runs in the process that asks: it reads
the cache, and on a miss queries DNS itself and hands the answer back, so
lookups from several processes run at once. The resolver is linked to the
process that opened it and stops when that process ends; a supervisor keeps
one running with `Supervisor.register(Resolver)` and `Server.of(Resolver)`:

```kex
using Net.DNS

let resolver = Resolver.system(CacheOptions {
  entries: 1024,
  maximumTtl: 1.hour,
  negativeTtl: 30.second
}).try
let name = Name.parse("localhost").try
let addresses = resolver.addresses(name).try
IO.printLine("${addresses.length} addresses")
IO.printLine("${resolver.statistics.hits} cache hits")
resolver.close
```

`lookup` supports A, AAAA, CNAME, MX, TXT, SRV, and PTR records. Kex reports
the resolver's DNSSEC state but does not independently validate DNSSEC; the
system resolver currently reports `Indeterminate`.

Use `Resolver.custom` for an isolated resolver configuration. It does not
modify the VM's system resolver:

```kex
using Net.DNS
using Net.IP, only: [Address]

let resolver = Resolver.custom(ResolverOptions {
  nameservers: [Nameserver {
    address: Address.parse("127.0.0.1").try,
    port: Net.Port.from(53).try
  }],
  search: [Name.parse("internal.example").try],
  retries: 2,
  timeout: 100.millisecond
}).try

let result = resolver.addresses(Name.parse("service").try)
resolver.close
```

The timeout bounds a query attempt, made by the process looking the name up. Search domains apply in order to single-label names, followed
by the name as written.

## Buffered HTTP/1.1

`using Net.HTTP` includes the public `HTTP` module along with types such as
`Client`, `Headers`, and `Response`. For an occasional request, use `HTTP.get`:

```kex
using Net.HTTP

match HTTP.get("https://example.com/") do
  Ok(response) => do
    IO.printLine("HTTP ${response.status.code}")
    IO.printLine(response.body.to(String).or("Body is not UTF-8 text"))
  end
  Error(error) => IO.printError(error.message)
end
```

These helpers open and close a short-lived client for each request. The body
is a `Binary`; `to(String)` returns `None` if it is not valid UTF-8. An HTTP
error status, such as 404, still returns `Ok(response)`. Inspect
`response.status.success?` to check for a 2xx response.

Use an explicit `Client` to reuse connections across requests and inspect
connection statistics. `Client.open` starts a process, a `Server<Client>`
holding the connection pool:

```kex
using Net.HTTP

let client = Client.open().try
let response = client.get("https://example.com/").try
if response.status.success? then
  IO.printLine(response.body.to(String).try)
else
  IO.printLine("HTTP ${response.status.code}")
end
IO.printLine("reused=${client.statistics.reusedConnections}")
client.close.try
```

The client validates request methods and headers, verifies HTTPS by default,
does not follow redirects, performs no hidden generic retry, bounds buffered
bodies, validates HTTP framing, and reuses only clean HTTP/1.1 connections.
Streaming bodies, cookies, redirects, compression and proxying are not part of
the current API.

A request runs in the process that sends it. The client lends that process
an idle connection to the origin, or room to open one, and takes it back once
the response is read, so requests from several processes run at once: up to
`PoolOptions.perOrigin` connections to one origin and `PoolOptions.total` in
all. A request that finds none free waits, counting the wait toward its
`timeout`; past `PoolOptions.queuedRequests` waiting, it fails with `Limit`.

The client is linked to the process that opened it and stops when that
process ends, closing its idle connections, so it never outlives its owner.
It is a server like any other: `link`, `monitor`, `alive?` and `watch` work on
it, and a supervisor keeps one under the name of its type:

```kex
Supervisor.start(restart: :only_crashed) do
  Supervisor.register(Client)          # a client with the default options
end
Server.of(Client).get("https://example.com/")
```

The server supports immutable ordered routes, exact paths, named `:segments`,
terminal `*wildcards`, GET-to-HEAD fallback, generated OPTIONS/405 responses,
sequential persistent requests, bounded concurrent handlers, and graceful
shutdown:

```kex
using Net.HTTP

foul health(request: Request<Binary>, context: Context) -> Response<Binary> do
  return Response.text(200, "ok")
end

let router = Router.build.get("/health", ~health)
let server = HTTP.start("http://127.0.0.1:0", router).try
IO.printLine("listening on ${server.url}")   # listening on http://127.0.0.1:58761
let report = server.stop.try
IO.printLine("completed=${report.completed} forced=${report.forced}")
```

`HTTP.start` returns once the server listens; `HTTP.serve` blocks until it
stops, for a program whose only work is serving. The URL says where to listen:
`http://`, a numeric address or `localhost`, and a port, where port 0 asks for
a free one. Any other scheme, a missing host or port, a path other than `/`, a
query or a fragment is a `Parse` error. `server.url` is the URL the server
answers on, with the port it got. `Server.start` and `Server.serve` take a
`TCP.Endpoint` instead, and `server.localAddress` returns one: a `Net.Port`
prints as its number and an endpoint as `host:port`, an IPv6 host in brackets.

Request lines, header sections/counts, bodies, handler concurrency, backlog,
and graceful shutdown are bounded. Streaming, middleware/groups, forms,
multipart, Expect/continue hooks, event feeds, and TLS serving remain tracked
work.

## WebSocket client

The BEAM client implements strict RFC 6455 `ws` and verified `wss` handshakes,
ordered subprotocols, masked client frames, high-level fragmented text/binary
messages, close validation, message limits, and automatic pong replies:

```kex
using Net.HTTP.WebSocket

let socket = WebSocket.connect("wss://example.com/events", ClientOptions {
  subprotocols: ["events.v1"]
}).try
socket.send(TextMessage("hello"))
let message = socket.receiveMessage()
IO.printLine("${message}")
socket.close
```

`receiveMessage` is spelled out because `receive` is a Kex process keyword.
Extensions are not negotiated. Raw-frame access, heartbeat, automatic
reconnection, mocks, and browser WebSockets remain design work.

`receiveMessage()` waits for the next message for as long as the peer stays
connected — an idle client is not an error, and a WebSocket is routinely left
open indefinitely with nothing to say for long stretches (a chat room's
participants, most of the time). A real disconnect still answers with a
`Closed` error rather than hanging forever. `receiveMessage(timeout: Duration?)`
makes the deadline explicit instead of implicit in whether you passed an
argument: `None` waits exactly as long as the bare form does, and
`Just(duration)` gives up and answers `Timeout` once `duration` elapses:

```kex
match connection.receiveMessage(timeout: Just(30.second)).try do
  TextMessage(text) => handleEvent(text)
  _          => sendPing(connection)   # nothing in 30s — check the peer is alive
end
```

A `Timeout` from the bounded form means exactly that — no message arrived in
time — and is distinct from `Closed`; only the latter means the connection is
gone.

## WebSocket server

A route handler decides whether to accept a handshake and returns the result
like any other `Response<Binary>` — `Net.HTTP.Server` recognizes what it
actually is. A request that isn't a syntactically valid handshake (wrong
method, missing `Sec-WebSocket-Key`, unsupported `Sec-WebSocket-Version`) is
answered automatically without reaching the decision. `Net.HTTP` and
`Net.HTTP.WebSocket` each have their own unrelated `ClientOptions` record,
so importing both together needs `except:` to keep the name unambiguous:

```kex
using Net.HTTP.WebSocket
using Net.HTTP, except: [ClientOptions]
using Net.Socket

foul serveChat(socket: Connection) -> Void do
  match socket.receiveMessage.try do
    TextMessage(text) => socket.send(TextMessage(text)).try
    _ => Void
  end
end

foul socketRoute(request: Request<Binary>, context: Context) -> Response<Binary> = WebSocket.upgrade(request) do |handshake|
  if handshake.subprotocols.contains?("chat.v2")
    let handler : Connection -> Void = { |socket| serveChat(socket) }
    Accept(handler, Headers.empty, Just("chat.v2"))
  else
    Reject(Response.text(426, "chat.v2 required"))
  end
end

let router = Router.build.get("/socket", ~socketRoute)
```

`Accept`'s `handler` runs in its own process with the negotiated server
`Connection` once the 101 response is sent; its return value is discarded.
`Accept`'s `headers` are added to the 101 response, minus any name that
manages the handshake itself. Server frames are unmasked and incoming client
frames are required to be masked, per RFC 6455 — the opposite of the client
side above.

## Explicit retry

Networking never retries a request implicitly. Import `Control.Retry` to wrap
an operation when repeating it is safe:

```kex
using Control.Retry
using Net.HTTP

let schedule = Retry.Schedule {
  attempts: 4, delay: 100.millisecond, backoff: 2.0,
  maximumDelay: 2.second, maximumTotalDelay: Just(5.second), jitter: 0.25
}
let result = Retry.run(schedule: schedule) do
  HTTP.get("https://api.example.com/inventory")
end
```

`Ok` returns immediately; `Error` retries until the schedule is exhausted,
then returns the last error unchanged. HTTP 429/503 responses are `Ok`, so
use explicit `Retry.again` / `Retry.done` decisions to classify their statuses.
A shared schedule carries settings, not shared attempt state. Named `sleeper:`
and `random:` hooks support deterministic tests independently.

See [Retrying operations](retrying.md) for complete examples, schedule timing,
error selection, final-result handling, and testing. A cumulative-sleep limit
is not a request deadline; configure request timeouts separately.
