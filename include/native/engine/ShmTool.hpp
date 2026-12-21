#pragma once

#include "Registry.hpp"

#include <iostream>

namespace native::engine {

/// The tool that reads the shared memory of the engine instances on the host (doc/engine/shm.md):
///
///   nnshm [--dir DIR] ls [INSTANCE]                               instances, their state and segments
///   nnshm [--dir DIR] symbols INSTANCE TYPE [--json]              the symbols of a table
///   nnshm [--dir DIR] lvc INSTANCE NODE [MESSAGE] [--symbol S] [--json]   the latest messages of an LVC node
///
/// It reads the records with the types of the registry: an application links nodenative_shm_main with the libraries
/// of its messages and symbols, like its engine, and the tool refuses a type it doesn't know. It never writes the
/// shared memory. Returns 0, 1 after an error (written to err), or 2 for a wrong command line.
int runShmTool(int argc,
               const char *const *argv,
               Registry &registry = Registry::instance(),
               std::ostream &err = std::cerr,
               std::ostream &out = std::cout);

} // namespace native::engine
