// The main() of an engine: link nodenative_engine_main with the libraries of the application's nodes, messages and
// symbols, which register themselves (link them whole: $<LINK_LIBRARY:WHOLE_ARCHIVE,...>). An application with its
// own main() calls native::engine::runMain() or uses Engine directly.
#include <native/engine/Main.hpp>

int main(int argc, char **argv) { return native::engine::runMain(argc, argv); }
