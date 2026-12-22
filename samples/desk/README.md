# Desk: a React UI on the engine

A trading desk, simulated: an engine of nodenative makes the quotes, matches the orders of a React application, keeps
the positions and measures its latency, and serves the application and its JSON API with the HttpServer node. Nothing
else runs: no web server, no database, no message broker.

```bash
cmake -S . -B out/cmake -G Ninja && ninja -C out/cmake desk     # the engine (from the root of the repository)
cd samples/desk/ui && npm ci && npm run build && cd -          # the UI, into samples/desk/ui/dist (Node.js 22 or 24)
out/cmake/desk -c samples/desk/desk.yaml                        # http://127.0.0.1:8080
```

Sign in as `trader` (password `trader`) to trade, `viewer` to look, or `admin` to add symbols too. For the UI's own
development, `npm run dev` serves it on http://localhost:5173 with hot reload and sends `/api` to the engine.

## What runs where

```
thread feed   QuoteSimulator ──Quotes──┬──────────────> toDesk (Disruptor) ──> thread desk: Matcher, PositionKeeper
thread web    HttpServer ─────Orders───┘                                              │ Executions, Positions
                  ▲                                                                   ▼
                  │  JSON, streams    latest (LVC): Quotes, Positions        market (ConflatedDisruptor)
                  └────────────────── blotter (Disruptor): Executions, Latency  <── thread latency: LatencyMonitor
```

| Part | What it shows | Where |
|---|---|---|
| `QuoteSimulator` | a node with a timer on its thread, a table read as records (`rows<Instrument>()`) | [nodes.cpp](nodes.cpp) |
| `Matcher` | a node that reads a Disruptor node with a poller, rejects with a reason, measures its latency (`addLatency`) | [nodes.cpp](nodes.cpp) |
| `PositionKeeper` | a subscriber on the thread of its publisher, without a ring | [nodes.cpp](nodes.cpp) |
| `WhoAmI` | a plugin of the HTTP server: `GET /api/me` gives the user of the request | [nodes.cpp](nodes.cpp) |
| Users and roles | BasicAuth with the table `users`, passwords hashed with `desk --hash-password`; each plugin has its roles | [desk.yaml](desk.yaml) |
| Orders | MsgPublisher: `POST /api/orders/Orders/AAPL` with `{"orderId": 7, "side": 1, "qty": 100, "price": 0}`, for the role trader | [OrderTicket.tsx](ui/src/components/OrderTicket.tsx) |
| Latest values | Lvc: `GET /api/latest/Quotes`, `GET /api/latest/Positions/AAPL`, read without a lock from the LVC node | [useDesk.ts](ui/src/useDesk.ts) |
| Streams | MsgSubscriber: `GET /api/stream/market` (conflated: the latest only, a slow browser never slows the engine), `GET /api/stream/blotter` (every execution, again after a reconnect with `after`) | [api.ts](ui/src/api.ts) |
| Reference data | Table: `GET /api/ref/instruments`, `GET /api/ref/instrument?name=VOD` | [Reference.tsx](ui/src/components/Reference.tsx) |
| Symbols | Symbols: the table `main` and its IDs; `POST /api/admin/symbols/main/symbols` for an admin | [Reference.tsx](ui/src/components/Reference.tsx) |
| Latency | the LatencyMonitor node publishes the matcher's p50, p99 and max every second, into the blotter stream | [LatencyChart.tsx](ui/src/components/LatencyChart.tsx) |
| The application | StaticFile with `spa: true`: `/instruments/AAPL` is a page of the UI, also after a reload; `cache: 365d` for the files with a hash in their name; `.br` and `.gz` made once by the build ([compress.mjs](ui/scripts/compress.mjs)) | [desk.yaml](desk.yaml) |

The API with curl:

```bash
curl -u trader:trader http://127.0.0.1:8080/api/latest/Quotes/AAPL
curl -u trader:trader -H 'Content-Type: application/json' -d '{"orderId": 1, "side": 1, "qty": 10}' \
  http://127.0.0.1:8080/api/orders/Orders/AAPL
curl -u trader:trader -N 'http://127.0.0.1:8080/api/stream/blotter?after=0'    # a line of JSON per event
```

## Notes

- The UI asks the engine with `fetch(..., {credentials: 'omit'})` and its own `Authorization` header: a browser shows
  its own login dialog for a 401 of Basic authentication only when the request includes its credentials, so a wrong
  password goes to the UI's form. The credentials stay in the memory of the page: a reload asks for them again.
  Use https outside of a demo (an `https` listener in desk.yaml, with a certificate and key that are not in git).
- The trader of an order is what the UI says, not checked: a node that needs the user would get it from a plugin.
- The streams are `fetch()` with a `ReadableStream` (lines of JSON), which can send the `Authorization` header; an
  `EventSource` or a WebSocket can't, and would need a cookie or a token in the URL.
- The latency of the matcher includes what its executions cost: the PositionKeeper, the rings and the LVC node they
  go to. One order at a time is in cold caches: a few microseconds.

## Tests

- `out/cmake/desk_test` ([desk_test.cpp](desk_test.cpp)): the engine of desk.yaml on a free port, and the API as the UI
  uses it: users and roles, reference data and symbols, orders, executions, positions, latency, rejected orders.
- `cd ui && npm test`: the UI from the user's side (Testing Library), against faked answers of the engine; `npm run lint`
  checks the formatting and the types.
