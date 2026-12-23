#include <iostream>
#include <native/native.hpp>

using namespace native;

// usage: (executable) SRC_FILE DEST_FILE

Future<void> copy(std::shared_ptr<Loop> loop, std::string source, std::string destination) {
  try {
    const fs::file_handle in = co_await fs::open(source, fs::read_only);
    const fs::file_handle out = co_await fs::open(destination, fs::write_only | fs::create | fs::truncate);
    int64_t offset = 0;
    while (true) {
      std::shared_ptr<std::string> data = co_await fs::read(in, 64 * 1024, offset);
      if (data->empty()) {
        break;
      }
      offset += co_await fs::write(out, *data, offset);
    }
    co_await fs::close(in);
    co_await fs::close(out);
    std::cout << offset << " bytes copied\n";
  } catch (const FutureError &e) {
    std::cerr << "error: " << e.message() << "\n";
  }
}

int main(int argc, char **argv) {
  if (argc < 3) {
    std::cout << "usage: " << argv[0] << " SRC_FILE DEST_FILE" << std::endl;
    return 1;
  }
  std::shared_ptr<Loop> loop = Loop::Create();
  copy(loop, argv[1], argv[2]);
  run();
  return 0;
}
