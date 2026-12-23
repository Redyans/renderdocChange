// Decode the SMOL-V payloads produced by Unity's Android Vulkan compiler.
// smolv.cpp/h from aras-p/smol-v 6303e979b59153ee7007fd14e06d3fed8687b64c (public domain).
#include <cstdint>
#include <fstream>
#include <vector>
#include "smolv.h"

int wmain(int argc, wchar_t **argv)
{
  if(argc != 3)
    return 1;
  std::ifstream src(argv[1], std::ios::binary | std::ios::ate);
  const auto size = src.tellg();
  if(size < 24 || size > 64 * 1024 * 1024)
    return 2;
  std::vector<char> input(static_cast<size_t>(size));
  if(!src.seekg(0).read(input.data(), size))
    return 3;
  const size_t bytes = smolv::GetDecodedBufferSize(input.data(), input.size());
  if(bytes < 20 || bytes % 4 || bytes > 128 * 1024 * 1024)
    return 4;
  std::vector<uint32_t> words(bytes / 4);
  if(!smolv::Decode(input.data(), input.size(), words.data(), bytes))
    return 5;
  std::ofstream dst(argv[2], std::ios::binary);
  dst.write(reinterpret_cast<const char *>(words.data()), bytes);
  dst.close();
  return dst ? 0 : 6;
}
