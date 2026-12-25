/// @file
/// Command-line entrypoint for converting a binary asset into a C++ byte-array source file.

#include <iostream>
#include <string_view>
#include <vector>

#include "tools/AssetToCpp.h"

int main(int argc, char* argv[]) {
  std::vector<std::string_view> args;
  if (argc > 1) {
    args.reserve(static_cast<std::size_t>(argc - 1));
    for (int i = 1; i < argc; ++i) {
      args.emplace_back(argv[i]);
    }
  }
  return donner::tools::RunAssetToCppCli(args, std::cerr);
}
