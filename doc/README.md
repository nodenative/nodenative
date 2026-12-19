# nodenative documentation

nodenative is a C++23 port of the node.js API on libuv, built for low latency: an event loop, futures and coroutines,
HTTP/1.1, HTTP/2 and HTTP/3, and an engine of nodes that exchange messages.

Read in this order:

1. [Architecture](architecture.md): the event loop, futures and coroutines, the HTTP server and client, one loop per CPU.
2. [Engine](engine/README.md): nodes, symbols and messages, created from a config file.
   1. [Records](engine/records.md): the plain data structs that messages and symbols are made of.
   2. [Messages](engine/messages.md): message types, message names, dispatchers.
   3. [Symbols](engine/symbols.md): tables of instruments, venues and other symbols.
   4. [Registry and engine](engine/registry.md): how types are registered and instances created.
   5. [Config](engine/config.md): the config file, interpolation, the command line.

Build, run and benchmark: see the [README](../README.md) of the repository.
