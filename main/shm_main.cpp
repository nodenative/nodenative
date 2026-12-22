// The main() of the shared memory tool (nnshm, doc/engine/shm.md): link nodenative_shm_main with the libraries of the
// application's messages and symbols, which register themselves (link them whole: $<LINK_LIBRARY:WHOLE_ARCHIVE,...>),
// so that it reads their records. An application with its own main() calls native::engine::runShmTool().
#include <native/engine/ShmTool.hpp>

int main(int argc, char **argv) { return native::engine::runShmTool(argc, argv); }
