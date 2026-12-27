# HTTP server node

The `HttpServer` node serves HTTP/1.1, HTTP/2 and HTTP/3 from the engine, with plugins that the config mounts at
paths. It runs on threads, each an event loop of nodenative's HTTP server (`http::Cluster`): a connection stays on one
thread, and nothing is locked while a request is processed. The first one is the node's `thread` (a [thread of the
engine](threads.md#threads), whose loop it shares with the other nodes there), the others are its own; without
`thread`, the first one is the thread that starts the engine. Give it a libuv thread (the default): a busy thread runs
its loop only every `interval` (1 ms by default), and the requests of the first thread would wait for it.

```yaml
nodes:
  - name: web
    type: HttpServer
    thread: web
    params:
      threads: 1                    # event loops; on macOS the first one gives the connections to the others,
                                    # on Windows it keeps them all
      listeners:
        - http: 0.0.0.0:8080        # HTTP/1.1, and HTTP/2 with prior knowledge (h2c)
        - https: 0.0.0.0:8443       # HTTP/2 or HTTP/1.1, chosen by ALPN
          cert: cert.pem            # relative to this config file
          key: key.pem
        - h3: 0.0.0.0:8443          # HTTP/3 over QUIC (UDP): the https responses advertise it with Alt-Svc
          cert: cert.pem
          key: key.pem
      idleTimeout: 30s              # a connection without request
      responseTimeout: 60s          # a request without response
      maxBodySize: 1048576          # bytes of a request body; a larger one gets 413
      plugins:
        - type: StaticFile
          path: /
          root: ui/dist
          spa: true
```

Every listener is optional: a server with only `http`, or only `https` and `h3`. An `https` or `h3` listener asks the
clients for a certificate with `clientCa`, a PEM file of the authorities that sign them (mutual TLS): a client without
one still connects, unless `clientCert: require`; a certificate of another authority fails the handshake. SslAuth turns
the certificate into a user. HTTP/3 needs nodenative built with
`NNATIVE_HTTP3` (the default). Handlers don't see the version: a plugin works for all of them.

The node listens from `startPublish`, once every node receives, because a request may publish a message; it closes in
`preStopPublish`. A port that is taken fails the start of the engine.

## Plugins

The entries of `plugins` run in the order of the config, each for the paths under its `path` (`/` without one): a
plugin at `/api` gets `/api` and `/api/orders`, not `/apis`. A plugin that sends the response ends the chain; a request
that no plugin answers gets 404. So a plugin that checks the users comes first, and the static files of the application
come last:

```yaml
plugins:
  - { type: BasicAuth, users: staff }                     # finds the user of a request, if it has credentials
  - { type: Hello, path: /api, roles: [admin, trader] }   # only for these roles
  - { type: StaticFile, root: ui/dist, spa: true }        # for everybody
```

Every entry may have `roles`: the plugin then only runs for a user with one of them, or for any user with `"*"`. A
request without user gets 401 with the challenges of the node's authentication plugins (`WWW-Authenticate`), a user
without the roles 403.

A `path` is a [URI template](../architecture.md#http): `/api/:version` mounts the plugin under `/api/v1`, `/api/v2`...,
and its routes find `version` in the request's `getUriTemplateValues()`.

### StaticFile

Serves the files of a folder, such as the build of a single page application (SPA).

| Key | Default | |
|---|---|---|
| `root` | | The folder, relative to the config file |
| `index` | `index.html` | The file of a folder: `/docs/` and `/docs` serve `docs/index.html` |
| `spa` | `false` | A path without a file and without `.` in its last segment gets the root's index, when the request accepts `text/html` (a browser's navigation): the application's own routes, such as `/orders/42`. A `fetch()` of an unknown API path still gets 404. |
| `cache` | | `Cache-Control: public, max-age` of the files, e.g. `365d` for assets with a hash in their name. Without it: `no-cache`. The index always has `no-cache`. |
| `maxSize` | 256 MiB | Of all the files |

The files are read once, when the node is created, so a request never waits for the disk; a new build needs a restart.
Only these files exist for a request: `..` or a link can't reach other files. Each file has an `ETag` (a hash of its
content), and `If-None-Match` gets 304. `app.js.br` or `app.js.gz` next to `app.js` are sent instead of it, with
`Content-Encoding`, to the clients that accept them: compress the build once (e.g. `vite-plugin-compression`), not each
response.

## Users and roles

The plugins that authenticate find the user of a request and set it as the request's `getPrincipal()`: a name, roles,
and the scheme that authenticated it. They don't refuse a request without credentials: the next plugins run, and the
`roles` of an entry decide. Credentials that are wrong get 401 at once.

The users are a [table](tables.md) of the engine, by default named `users`, with the columns `name`, `roles` (names
separated by `,` or spaces) and `password`: a CSV file, or rows in the config.

```yaml
tables:
  - name: users
    rows:
      - { name: ann, roles: "admin, trader", password: "$pbkdf2-sha256$600000$eN4GK...$nDxXQ..." }
      - { name: bob, roles: trader }        # no password: only another scheme authenticates bob
```

A password is kept as a hash: `engine --hash-password` reads it from the input and writes
`$pbkdf2-sha256$ITERATIONS$SALT$HASH` (PBKDF2-HMAC-SHA256, 600,000 iterations, a random salt; `crypto::hashPassword()`).
Checking it takes about 0.3 s on purpose, so that a stolen table is slow to attack: BasicAuth checks it on the thread
pool, not on the loop, then each thread of the server remembers the user and the password (a keyed hash of them, up to
10,000) and the next requests of the user cost a SHA-256.

### BasicAuth

`Authorization: Basic` with the name and the password of a user. Keys: `users` (the table, `users`), `realm` (the
node's name). An unknown user takes as long as a wrong password, so the time of an answer doesn't tell which users
exist. Use it over https: the password is in every request.

### TokenAuth

A token per client, e.g. a service: `Authorization: Bearer TOKEN`, or another header with the token alone (`header:
X-API-Key`). Keys: `tokens` (a table: `hash`, `name`, and `roles` unless `users` gives them), `users` (optional: the
roles of the token's user come from this table), `header` (`Authorization`).

```yaml
tables:
  - name: apiKeys
    rows:
      - { hash: 9b84c1cbf9b4ac7631350160a98b806c956967cdc15dd7e6616977170bd7c79e, name: pricer, roles: trader }
nodes:
  - type: HttpServer
    params:
      plugins:
        - { type: TokenAuth, tokens: apiKeys }
```

`engine --new-token` writes a random token (32 bytes, base64url), for the client, and its SHA-256 in hexadecimal, for
the table: a copy of the config doesn't give the tokens. A token is random, so a fast hash is enough.

### SslAuth

The certificate of the client names the user: it needs a listener with `clientCa`. Keys: `name`, the field of the
certificate that is the user's name (`commonName`, the default; `email`, the first e-mail address of its
subjectAltName; `subject`, as in RFC 2253: `CN=ann,O=Example`; `fingerprint`, its SHA-256 in hexadecimal), and `users`
(optional). With `users` the user must be in the table, which gives the roles; without, every certificate the
authorities signed is a user without roles, enough for `roles: "*"`.

```yaml
      listeners:
        - https: 0.0.0.0:8443
          cert: cert.pem
          key: key.pem
          clientCa: clients-ca.pem
      plugins:
        - { type: SslAuth, users: users }
        - { type: StaticFile, path: /admin, roles: [admin], root: admin }
```

The TLS handshake checks the certificate once per connection; the requests that follow cost a lookup. A handler reads
it with `connection->getPeerCertificate()`, on every HTTP version.

### OAuth

OAuth 2.0 access tokens that are JWTs (RFC 9068), signed by their issuer, e.g. Keycloak, Entra ID, Okta, Auth0:
`Authorization: Bearer` with a token. The server checks the signature with the public keys of the issuer (its JWK
set), and the claims: `exp` and `nbf` (with a leeway for the clocks), `iss`, `aud`. It never asks the issuer about a
token.

```yaml
plugins:
  - type: OAuth
    issuer: https://login.example.com/realms/main            # iss of the tokens
    audience: trading-ui                                     # optional: aud must have it
    jwks: https://login.example.com/realms/main/protocol/openid-connect/certs   # or a file: keys.json
    rolesClaim: realm_access.roles                           # optional: the roles in the token
  - { type: TokenAuth, tokens: apiKeys }                     # after OAuth: the other Bearer tokens
```

Keys: `issuer`, `audience`, `jwks` (a URL, or a file read once), `jwksCa` (optional: the authorities of the URL's
certificate, else the system's), `refresh` (`1h`: how often the keys of the URL are read again), `leeway` (`60s`),
`name` (`sub`: the claim that is the user's name, e.g. `email` or `preferred_username`), `rolesClaim` (a list, or a
text such as the `scope` "read write"), `users` (optional: then the user must be in the table, which gives the roles,
and `rolesClaim` is not read). A claim is a member of the payload, else a path through objects with '.'.

The algorithms are RS256, RS384, RS512, PS256, PS384, PS512, ES256, ES384, ES512 and EdDSA, each only with a key of its
type, and with the key's own `alg` when the key has one: `none` and HMAC (HS256), with a secret that the issuer and the
server would share, are refused. RSA keys have 2048 bits at least.

Each thread of the server reads the keys of the URL itself, when it starts and then every `refresh`, and remembers
each token it checked until the token expires (up to 10,000): the next requests with the token cost a lookup and no
signature. A token of a key that the thread doesn't know reads the keys again, at most every 10 s: the issuer may have
a new key. Until the first keys arrive, requests with a token wait; without keys they get 503. A wrong token gets 401
with `error="invalid_token"` and why (RFC 6750); a request without a token, or with one that isn't a JWT, goes on to
the next plugins, so put TokenAuth after OAuth.

`crypto::verifyJwt()`, `crypto::signJwt()` and `crypto::publicJwk()` (`native/crypto/Jwt.hpp`) check, sign and
publish tokens elsewhere, e.g. for a service that issues its own.

### KerberosAuth

The users of a Kerberos realm or an Active Directory domain, without a password: the browser of a user logged in to the
domain sends a ticket for the service (SPNEGO, RFC 4559: `Authorization: Negotiate`). It needs nodenative built with the
GSSAPI of MIT Kerberos: `-DNNATIVE_GSSAPI=ON` (`brew install krb5`, `apt install libkrb5-dev`).

```yaml
plugins:
  - type: KerberosAuth
    keytab: /etc/web.keytab                      # the keys of HTTP/web.example.com@EXAMPLE.COM
    realm: EXAMPLE.COM                           # optional: only its users, named without it: alice
    users: staff                                 # optional: the user must be in the table, which gives the roles
```

Keys: `keytab` (the file of the service's keys, from `kadmin` or `ktpass` for Active Directory; else the default of
Kerberos, `KRB5_KTNAME`), `principal` (optional: the service's, `HTTP/web.example.com@EXAMPLE.COM`; else any of the
keytab), `realm` (optional: else the name is the whole principal, `alice@EXAMPLE.COM`), `users` (optional: else a user
without roles, enough for `roles: "*"`), `keepConnection` (`true`).

The service's principal is `HTTP/` and the name of the server that the browser has in its URL, and the browser sends a
ticket only to the servers its policy allows (Chrome and Edge: `AuthServerAllowlist`; Firefox:
`network.negotiate-auth.trusted-uris`). It asks for one after a 401 with `WWW-Authenticate: Negotiate`, so put the
plugins that need a user behind `roles`.

A ticket is checked on the thread pool: the keytab and the replay cache, which refuses a token seen before, are files.
The answer has the server's token (`WWW-Authenticate: Negotiate ...`), with which the browser checks that the server has
the key. Browsers treat Negotiate as authentication of the connection: after the handshake they send the next requests
of an HTTP/1.1 connection without a ticket. With `keepConnection` the connection keeps its user for them (as IIS does,
`ServerConnection::keepPrincipal()`); a new ticket replaces it, a wrong one removes it. Don't put a proxy that shares
its connections to the server between users in front of it. HTTP/2 and HTTP/3 have no authentication of the connection
(RFC 9113): there each request needs its ticket, and browsers based on Chromium switch to HTTP/1.1 for a server that asks
for Negotiate.

A ticket of a user that the realm or the table doesn't have authenticates nobody: the request goes on, and the plugins
with roles answer 401. A ticket that is wrong, a replay or for another service gets 401.

## Messages, tables and symbols

The answers are JSON (`Content-Type: application/json`), and an error is `{"error": "why"}`. Symbols in the paths are
the names of a table of `main` (or of a type derived from it), else their IDs, percent-encoded: `BRK%20B`. A
`SymbolIdOf` field of a message or a symbol ([symbols](symbols.md#a-symbol-in-a-field-symbolidof)) is the name of its
symbol in the JSON, both ways, and `null` for `UndefinedSymbol`.

### MsgPublisher

Publishes the JSON of a request as a message: an order from a UI, a command, a setting.

```yaml
nodes:
  - type: HttpServer
    name: web
    thread: web                         # required: the thread its messages are published on
    params:
      threads: 2
      plugins:
        - type: MsgPublisher
          path: /api/publish
          symbols: main                 # optional: the symbols of the paths
          messages:                     # the names it publishes and their types, as for a TcpSubscriber
            Orders: trading.Order
            Book: { type: md.Book, capacities: [64, 256] }
```

`POST /api/publish/Orders/AAPL` with `{"orderId": 7, "price": 70, "qty": 7}`, or an array of them, publishes each for
the symbol AAPL (`POST /api/publish/Orders`: without symbol), and answers `{"published": 1}`. The fields are those of
[the JSON form of the record](records.md): one missing gets its default, an unknown one an error. Every message of an
array is read before the first is published, so a wrong one publishes none (400). An unknown name or symbol gets 404:
the plugin never adds a symbol.

A browser that sends many messages opens a WebSocket on the path instead (`new WebSocket('wss://host/api/publish')`).
Each text message is `{"message": "Orders", "symbol": "AAPL", "data": {...}}`, `data` an object or an array of them,
`symbol` only with `symbols`. Each is answered in order, with `{"published": 1}` or `{"error": "why", "status": 404}`;
an `id` (any JSON) is given back as it came: `{"id": 7, "published": 1}`.

The messages are published on the server's first thread, whichever thread has the connection: the others pass it the
request and answer when it is done. That thread is the node's `thread`, so a node of another thread that subscribes
gets them through a [Disruptor node](threads.md), as from any other node. Publishing costs the subscribers of that
thread; the HTTP threads don't wait for a lock.

### Lvc

The latest messages that [LVC nodes](threads.md#lvc-node) keep: prices, states.

```yaml
- { type: Lvc, path: /api/latest, messages: [Quotes, Status], symbols: main }
```

`GET /api/latest/Quotes/AAPL` gives `{"symbol": "AAPL", "version": 12, "message": {"price": 101, ...}}`, 404 without one;
`GET /api/latest/Quotes` an array of them, of every symbol that has one. `version` counts the messages of the symbol:
a client polls and sees whether it changed. A read copies the cell and never waits for its publisher, as for a node
(`LvcSubscriber`); the threads of the server share the readers, which write nothing.

### Table

Queries of [tables](tables.md) that the config names: a request chooses one and gives its parameters, never SQL.

```yaml
- type: Table
  path: /api/ref
  queries:
    venues: venues                                                     # every row
    venue: { table: venues, key: [code], columns: [code, name, lot] }  # GET /api/ref/venue?code=XNYS
    fees: { sql: "SELECT * FROM fees WHERE venue = $1 AND tier >= $2", params: [venue, tier] }
```

`GET /api/ref/venues` gives an array of objects, a key per column, `null` for an empty cell. With `key`, the rows whose
key columns have the values of the request's parameters (`[]` for none), with `columns`, only those columns. The
answers of a table are made at the start, one for each key, so a request costs a lookup: the tables of the engine
don't change while it runs.

`sql` needs [DuckDB](tables.md#duckdb-sql-and-parquet). The parameters of the request, in the order of `params`, are the values of `$1`,
`$2`...: DuckDB binds them in a prepared statement and casts them to the types the query gives them, so
`?tier=0%20OR%201%3D1` is a value that isn't a number (400), not SQL. A query runs on the thread pool, one at a time
(`Engine::query()`); a request without one of the parameters gets 400.

### Symbols

The [symbol tables](symbols.md) of the engine: what they hold, and the IDs of symbols, which a client then gives to the
other plugins or to its own nodes.

```yaml
- { type: Symbols, path: /api/symbols, symbols: [main, equity.Stock] }    # info, list, get, find
- { type: Symbols, path: /api/admin/symbols, symbols: equity.Stock, operations: [create], roles: [admin] }
```

`symbols` names the tables (a symbol type the config activates), `operations` what the plugin answers: `info`, `list`,
`get`, `find` and `create`, all but `create` by default. Two entries with their own `roles` give the operations to
different users. `maxList` is the most symbols of one answer (1000).

| Operation | Request | Answer |
|---|---|---|
| info | `GET /api/symbols`, `GET /api/symbols/equity.Stock` | `{"type": "equity.Stock", "version": 1, "parents": ["main"], "identity": "main", "size": 120, "capacity": 5000, "arrays": {"listings": 4}}`, an array of them for every table |
| list | `GET /api/symbols/main/symbols?from=0&limit=100` | `{"size": 120, "symbols": [{"id": 0, "symbol": {"name": "AAPL"}}, ...], "next": 100}`: `next` only when more follow |
| get | `GET /api/symbols/main/symbols/AAPL`, `GET /api/symbols/main/ids/0` | `{"id": 0, "symbol": {"name": "AAPL"}}`, 404 for none |
| find | `POST /api/symbols/main/find` with `{"name": "AAPL"}` | `{"id": 0}`, 404 for none; for an array of symbols an array, `{"id": null}` for one that is not there |
| create | `POST /api/admin/symbols/equity.Stock/symbols` with `{"h": {"name": "AAPL"}, "currency": 840, "listings": [...]}` | `{"id": 0, "created": true}`: the ID of the equal symbol, added if there is none; an array for an array |

A symbol is [the JSON form of its record](records.md): the parent is `h`, the arrays are arrays of objects. `find`
reads the fields that tell symbols apart (`hash()` and `operator==`), here the name. `create` reads every symbol of
the request before it adds one: an unknown field, or an array larger than the capacities of the table, adds none (400),
and so does a table without room for all of them (507). Like `getIndex()` at a level, `create` fills the levels whose
fields the JSON names, once ([filling the levels](symbols.md#filling-the-levels)): `{"h": {"name": "AAPL"}}` fills
the name, and the stock's fields stay to fill; naming `currency` or `listings` fills the stock's level, the fields it
doesn't name with 0. A symbol that is there already keeps the fields it has filled, and gets the levels it didn't have.
The node logs each new symbol with the user of the request.

Every thread of the server answers: a symbol table is read without a lock from any thread, and adding a symbol takes
its lock only for the threads that add (see [symbols.md](symbols.md)). A symbol shows the fields of the levels that
are filled, the others 0: the plugin copies the bytes filled before it writes the JSON, since a node may fill another
level meanwhile. A symbol type without `NN_FIELDS` has no JSON, the plugin refuses its table.

### MsgSubscriber

Sends the messages of a [Disruptor node](threads.md) to browsers, as they are published: a streamed response or a
WebSocket on HTTP/1.1, HTTP/2 and HTTP/3, or long polling.

```yaml
nodes:
  - type: ConflatedDisruptor             # never full: a slow browser never slows a publisher
    name: toWeb
    params: { symbols: main, messages: [Quotes, Orders] }
  - type: HttpServer
    thread: web
    params:
      plugins:
        - type: MsgSubscriber
          path: /api/stream
          disruptor: toWeb               # a Disruptor, ThrottleDisruptor or ConflatedDisruptor node
          messages: [Quotes, "/Book.*/"] # optional: the names it sends, all those of the disruptor without
          symbols: main                  # optional: names of the symbols, else their IDs
          poll: 5ms                      # how often the server reads the disruptor
          history: 1000                  # messages kept for clients that come back
          heartbeat: 15s
          maxClientBuffer: 1048576       # bytes waiting for a client before it is disconnected
```

Each message is a JSON object, numbered from 1 at each start:

```json
{"seq":12,"message":"Quotes","symbol":"AAPL","data":{"time":"2026-12-21T10:00:00Z","price":101}}
```

- `GET /api/stream`: a line of JSON per message (`application/x-ndjson`), read with `fetch()` and a `ReadableStream`.
  The first line is `{"seq":N}`, the number of the last message; it comes again as a heartbeat when nothing else did.
- The same with `Accept: text/event-stream`: Server-Sent Events, for an `EventSource`. Each message has `id: 12`,
  `event: Quotes` and `data:` its JSON; the heartbeat is a comment. An `EventSource` that reconnects sends
  `Last-Event-ID`, and gets the messages it missed.
- A WebSocket on the same path (`new WebSocket('wss://host/api/stream?messages=Quotes')`): a text message per line of
  JSON, the first `{"seq":N}`. The messages of the browser are ignored. `limit` closes it with 1000 (`limit`), a client
  that is too slow with 1008.
- `GET /api/stream/poll?after=12&timeout=25`: long polling, `{"seq": N, "events": [...]}`, at once when there are
  messages after 12, else when one comes or after `timeout` seconds (at most 60, 0 for now).

Parameters of all of them: `messages=Quotes,Orders` and `symbols=AAPL,MSFT` keep only those; `after=12` (or
`Last-Event-ID`) first sends the messages after 12 that the server still has; `limit=100` ends a stream after 100
messages. When some of the messages after `after` are not kept anymore, or the number is from before a restart, a
stream first sends `{"lost":true}` (`event: lost`), and a long poll has `"lost": true`.

```js
const response = await fetch('/api/stream?messages=Quotes');
const reader = response.body.pipeThrough(new TextDecoderStream()).getReader();
let rest = '';
for (;;) {
  const {value, done} = await reader.read();
  if (done) break;
  const lines = (rest + value).split('\n');
  rest = lines.pop();
  for (const line of lines) { const event = JSON.parse(line); if (event.message) show(event); }
}
```

The server's first thread reads the disruptor every `poll` (a ring can't wake a loop of libuv), encodes each message
once, and gives the batch to the other threads, which write it to their clients: the cost of a client is a write, not
an encoding. Each thread keeps the last `history` messages, and has one timer for the heartbeats and the long polls.
A stream has no response timeout. A client whose unsent bytes pass `maxClientBuffer` is disconnected, so a slow
client never keeps memory. When the server closes, the subscriber leaves the ring, so the publishers never wait for
it.

With a Disruptor or ThrottleDisruptor node, the publishers wait while the ring is full: give it a `capacity` for a
`poll` of messages. A server that publishes into the ring its MsgSubscriber reads (MsgPublisher) would wait for
itself: the start refuses it, use a ConflatedDisruptor node.

## Writing a plugin

A plugin type is a class derived from `HttpPlugin`, registered with `NN_REGISTER_HTTP_PLUGIN` and the keys of its entry
that it reads:

```cpp
#include <native/engine/HttpServerNode.hpp>
#include <native/http.hpp>

class Hello : public native::engine::HttpPlugin {
public:
  // In the node's constructor, before the engine starts: read the entry, register publishers and subscribers with
  // node.engine(). A ConfigError tells where the entry is wrong.
  Hello(native::engine::HttpServerNode &node, const native::engine::ConfigValue &entry)
      : _greeting(entry.has("greeting") ? entry["greeting"].asString() : "hello") {}

  // On each thread of the server, before it listens: the routes, under the plugin's path
  void setup(native::http::ServerPlugin &router, size_t thread) override {
    router.getSync("/hello/:name", [this](std::shared_ptr<native::http::ServerConnection> c) {
      c->getResponse().end(_greeting + " " + c->getRequest().getUriTemplateValues()["name"].getString());
    });
  }

private:
  std::string _greeting;
};
NN_REGISTER_HTTP_PLUGIN(Hello, "greeting")
```

```yaml
plugins:
  - { type: Hello, path: /api, greeting: hi }   # GET /api/hello/ann: "hi ann"
```

The routes of one thread run on that thread only. What the threads share (the plugin object) must be read only, or
thread safe. A plugin that serves every path under its mount itself overrides `http::ServerPlugin::execute(path,
connection)` in a router of its own, and adds it with `router.use("/", ...)`: StaticFile does so.

A plugin that starts something on a thread (a request of a client, a timer) cancels it in `close(thread)`, which the
node calls on each thread when the server closes: a thread ends only when nothing of its loop is left. OAuth aborts its
request for the keys there (`ClientRequest::abort()`).

The other hooks follow the [phases of the node](nodes.md): `init()` runs in the node's `init()`, once every node exists,
for readers of other nodes (`Engine::addLvcSubscriber()`, as Lvc does); `onRegisterMsg(dispatcher)` gets the message
names that get a publisher. A plugin that publishes registers its names in its constructor, with
`node.engine().registerMsg(node, name, info, symbols, ...)`, as MsgPublisher does: `symbols` is
`MsgSymbols::ofOrNone(table)` for a plugin with `symbols`, `MsgSymbols::any()` without
([Symbols of a message](nodes.md#symbols-of-a-message)).
