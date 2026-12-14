#include "axtui/png.hpp"

#include <zlib.h>

#include <cstdio>

namespace axtui {

bool write_png(const Canvas& c, const std::string& path) {
  struct Encoder {
    z_stream stream{};
    ~Encoder() { if (stream.state) deflateEnd(&stream); }
  } encoder;
  auto& stream = encoder.stream;
  if (deflateInit(&stream, 6) != Z_OK) return false;
  std::string packed;
  auto compress = [&](const Bytef* data, uInt size, int flush) {
    stream.next_in = const_cast<Bytef*>(data);
    stream.avail_in = size;
    do {
      if (!stream.avail_out) {
        constexpr uInt block = 65536;
        packed.resize(packed.size() + block);
        stream.next_out = reinterpret_cast<Bytef*>(packed.data() + packed.size() - block);
        stream.avail_out = block;
      }
      const int status = deflate(&stream, flush);
      if (status == Z_STREAM_END) return true;
      if (status != Z_OK) return false;
    } while (stream.avail_in || flush == Z_FINISH);
    return true;
  };
  // Feed each scanline directly from the canvas, prefixed by PNG filter 0.
  const Bytef filter = 0;
  bool ok = true;
  for (int y = 0; ok && y < c.height(); ++y) {
    ok = compress(&filter, 1, Z_NO_FLUSH) &&
         compress(c.row(y), c.width() * Canvas::channels, y + 1 == c.height() ? Z_FINISH : Z_NO_FLUSH);
  }
  packed.resize(stream.total_out);
  if (!ok) return false;
  auto be = [](uint32_t v) {
    return std::string{static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8), static_cast<char>(v)};
  };
  std::string out("\x89PNG\r\n\x1a\n", 8);
  auto chunk = [&](const char* type, const std::string& body) {
    out += be(static_cast<uint32_t>(body.size()));
    const size_t start = out.size();
    out += type;
    out += body;
    out += be(static_cast<uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(out.data() + start),
                                         static_cast<uInt>(out.size() - start))));
  };
  chunk("IHDR", be(static_cast<uint32_t>(c.width())) + be(static_cast<uint32_t>(c.height())) + std::string("\x08\x02\0\0\0", 5));
  chunk("IDAT", packed);
  chunk("IEND", "");
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
  return std::fclose(f) == 0 && ok;
}

}
