// box_writer.h — Step C1.8: write MP4 boxes.
//
// A box starts with its own size, but the size is only known once everything
// inside has been written. So: write 0, write the contents, come back and
// patch. Boxes nest, so the open ones form a stack.
//
// C++ scopes do the bookkeeping: box() returns a guard that closes the box
// when it goes out of scope, so the code is indented like the tree it writes:
//
//   BoxWriter w(out);
//   {
//     auto moov = w.box("moov");
//     {
//       auto mvhd = w.full_box("mvhd", 0, 0);
//       w.u32(0);  // creation_time
//       ...
//     }             // mvhd's size patched here
//   }               // moov's size patched here

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "core/bytes.h"
#include "mp4/box.h"

namespace wr::mp4 {

class BoxWriter {
 public:
  explicit BoxWriter(Bytes& out) : out_(out) {}

  // Closes its box when destroyed.
  class Scope {
   public:
    explicit Scope(BoxWriter& w) : w_(w) {}
    ~Scope() { w_.end(); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

   private:
    BoxWriter& w_;
  };

  [[nodiscard]] Scope box(const char (&type)[5]) {
    begin(fourcc(type));
    return Scope(*this);
  }
  // A full box: version (8 bits) + flags (24 bits) follow the header.
  [[nodiscard]] Scope full_box(const char (&type)[5], uint8_t version, uint32_t flags) {
    begin(fourcc(type));
    u32(uint32_t(version) << 24 | (flags & 0xffffff));
    return Scope(*this);
  }

  void u8(uint8_t v) { out_.push_back(v); }
  void u16(uint16_t v) {
    u8(uint8_t(v >> 8));
    u8(uint8_t(v));
  }
  void u32(uint32_t v) {
    u16(uint16_t(v >> 16));
    u16(uint16_t(v));
  }
  void u64(uint64_t v) {
    u32(uint32_t(v >> 32));
    u32(uint32_t(v));
  }
  void type(const char (&t)[5]) { u32(fourcc(t)); }
  void zeros(size_t n) { out_.insert(out_.end(), n, 0); }
  void bytes(const uint8_t* d, size_t n) { out_.insert(out_.end(), d, d + n); }
  void bytes(const Bytes& b) { bytes(b.data(), b.size()); }

  size_t position() const { return out_.size(); }
  // Overwrite a 32-bit field written earlier (a trun's data offset, known only later).
  void put_u32_at(size_t pos, uint32_t v) {
    out_[pos] = uint8_t(v >> 24);
    out_[pos + 1] = uint8_t(v >> 16);
    out_[pos + 2] = uint8_t(v >> 8);
    out_[pos + 3] = uint8_t(v);
  }

  // True when every box was closed and none was nested too deep.
  bool ok() const { return depth_ == 0 && !overflow_; }

 private:
  void begin(uint32_t type) {
    if (depth_ == starts_.size()) {
      overflow_ = true;
      return;
    }
    starts_[depth_++] = out_.size();
    u32(0);  // the size: patched in end()
    u32(type);
  }
  void end() {
    if (overflow_ || depth_ == 0) return;
    size_t start = starts_[--depth_];
    put_u32_at(start, uint32_t(out_.size() - start));
  }

  Bytes& out_;
  std::array<size_t, 12> starts_{};  // the open boxes; the deepest path we write is 7
  size_t depth_ = 0;
  bool overflow_ = false;
};

}  // namespace wr::mp4
