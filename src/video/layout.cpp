#include "video/layout.h"

#include <cstring>

namespace wr::video {

Frame Frame::make(int w, int h) {
  Frame f;
  f.width = w;
  f.height = h;
  f.y.assign(size_t(w) * size_t(h), 16);  // black
  f.u.assign(size_t(chroma_width(w)) * size_t(chroma_height(h)), 128);
  f.v.assign(f.u.size(), 128);
  return f;
}

Frame rgb_to_i420(const uint8_t* rgb, int w, int h) {
  Frame f = Frame::make(w, h);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      const uint8_t* p = rgb + 3 * (size_t(y) * size_t(w) + size_t(x));
      f.Y(x, y) = rgb_to_yuv({p[0], p[1], p[2]}).y;
    }
  // One colour per 2x2 block: the average of its (up to) four pixels. At an
  // odd right or bottom edge the block is smaller.
  for (int cy = 0; cy < f.ch(); cy++)
    for (int cx = 0; cx < f.cw(); cx++) {
      int r = 0, g = 0, b = 0, n = 0;
      for (int dy = 0; dy < 2; dy++)
        for (int dx = 0; dx < 2; dx++) {
          int x = 2 * cx + dx, y = 2 * cy + dy;
          if (x >= w || y >= h) continue;
          const uint8_t* p = rgb + 3 * (size_t(y) * size_t(w) + size_t(x));
          r += p[0], g += p[1], b += p[2], n++;
        }
      Yuv c = rgb_to_yuv({uint8_t((r + n / 2) / n), uint8_t((g + n / 2) / n), uint8_t((b + n / 2) / n)});
      f.U(cx, cy) = c.u;
      f.V(cx, cy) = c.v;
    }
  return f;
}

Bytes i420_to_rgb(const Frame& f) {
  Bytes out(size_t(f.width) * size_t(f.height) * 3);
  for (int y = 0; y < f.height; y++)
    for (int x = 0; x < f.width; x++) {
      Rgb c = yuv_to_rgb({f.Y(x, y), f.U(x / 2, y / 2), f.V(x / 2, y / 2)});
      uint8_t* p = &out[3 * (size_t(y) * size_t(f.width) + size_t(x))];
      p[0] = c.r, p[1] = c.g, p[2] = c.b;
    }
  return out;
}

Bytes to_i420_bytes(const Frame& f) {
  Bytes out(f.y);
  out.insert(out.end(), f.u.begin(), f.u.end());
  out.insert(out.end(), f.v.begin(), f.v.end());
  return out;
}

Bytes to_yv12_bytes(const Frame& f) {
  Bytes out(f.y);
  out.insert(out.end(), f.v.begin(), f.v.end());
  out.insert(out.end(), f.u.begin(), f.u.end());
  return out;
}

Bytes to_nv12_bytes(const Frame& f) {
  Bytes out(f.y);
  out.reserve(Frame::size_420(f.width, f.height));
  for (size_t i = 0; i < f.u.size(); i++) {
    out.push_back(f.u[i]);
    out.push_back(f.v[i]);
  }
  return out;
}

Bytes to_o_uyy_e_vyy_bytes(const Frame& f) {
  if (f.width % 2 || f.height % 2) return {};
  Bytes out;
  out.reserve(Frame::size_420(f.width, f.height));
  for (int y = 0; y < f.height; y += 2) {
    for (int x = 0; x < f.width; x += 2) {  // odd line (1st of the pair): U Y Y
      out.push_back(f.U(x / 2, y / 2));
      out.push_back(f.Y(x, y));
      out.push_back(f.Y(x + 1, y));
    }
    for (int x = 0; x < f.width; x += 2) {  // even line (2nd of the pair): V Y Y
      out.push_back(f.V(x / 2, y / 2));
      out.push_back(f.Y(x, y + 1));
      out.push_back(f.Y(x + 1, y + 1));
    }
  }
  return out;
}

bool from_i420_bytes(const uint8_t* p, size_t len, int w, int h, Frame& out) {
  if (w <= 0 || h <= 0 || len != Frame::size_420(w, h)) return false;
  out = Frame::make(w, h);
  std::memcpy(out.y.data(), p, out.y.size());
  std::memcpy(out.u.data(), p + out.y.size(), out.u.size());
  std::memcpy(out.v.data(), p + out.y.size() + out.u.size(), out.v.size());
  return true;
}

bool from_nv12_bytes(const uint8_t* p, size_t len, int w, int h, Frame& out) {
  if (w <= 0 || h <= 0 || len != Frame::size_420(w, h)) return false;
  out = Frame::make(w, h);
  std::memcpy(out.y.data(), p, out.y.size());
  const uint8_t* uv = p + out.y.size();
  for (size_t i = 0; i < out.u.size(); i++) {
    out.u[i] = uv[2 * i];
    out.v[i] = uv[2 * i + 1];
  }
  return true;
}

bool from_o_uyy_e_vyy_bytes(const uint8_t* p, size_t len, int w, int h, Frame& out) {
  if (w <= 0 || h <= 0 || w % 2 || h % 2 || len != Frame::size_420(w, h)) return false;
  out = Frame::make(w, h);
  for (int y = 0; y < h; y += 2) {
    for (int x = 0; x < w; x += 2) {
      out.U(x / 2, y / 2) = *p++;
      out.Y(x, y) = *p++;
      out.Y(x + 1, y) = *p++;
    }
    for (int x = 0; x < w; x += 2) {
      out.V(x / 2, y / 2) = *p++;
      out.Y(x, y + 1) = *p++;
      out.Y(x + 1, y + 1) = *p++;
    }
  }
  return true;
}

}  // namespace wr::video
