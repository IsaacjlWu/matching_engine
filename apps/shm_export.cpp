#include "sim/event_source.h"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>

int main(int argc, char** argv) {
  try {
    std::string name;
    std::uint64_t from = 0;
    std::uint64_t to = 0;
    std::string output;
    for (int index = 1; index < argc; ++index) {
      const std::string argument = argv[index];
      if (argument == "--shm" && index + 1 < argc) name = argv[++index];
      else if (argument == "--from-seq" && index + 1 < argc) from = std::stoull(argv[++index]);
      else if (argument == "--to-seq" && index + 1 < argc) to = std::stoull(argv[++index]);
      else if (argument == "--output" && index + 1 < argc) output = argv[++index];
      else throw std::runtime_error("usage: shm_export --shm NAME --from-seq N --to-seq M --output PATH");
    }
    if (name.empty() || output.empty()) throw std::runtime_error("shm and output are required");
    const auto result = sim::export_shm(name, from, to, output);
    if (!result.ok) {
      std::cerr << result.error << '\n';
      return 2;
    }
    std::cout << "{\"from_seq\":" << result.from_sequence << ",\"to_seq\":" << result.to_sequence
              << ",\"count\":" << result.count << ",\"hash\":" << result.hash << "}\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
