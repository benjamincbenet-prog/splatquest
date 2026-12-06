#include "splat_scene.h"

#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace {

constexpr float SH_C0 = 0.28209479177387814f;

uint32_t floatToHalf(float f) {
  uint32_t x;
  memcpy(&x, &f, 4);
  uint32_t sign = (x >> 16) & 0x8000;
  int32_t e = int32_t((x >> 23) & 0xff) - 127 + 15;
  uint32_t mant = x & 0x7fffff;
  if (e <= 0) {
    if (e < -10) return sign;
    mant |= 0x800000;
    return sign | (mant >> (14 - e));
  }
  if (e >= 31) return sign | 0x7c00;
  return sign | (uint32_t(e) << 10) | (mant >> 13);
}

uint32_t snorm16(float v) {
  int32_t i = int32_t(std::lround(std::clamp(v, -1.f, 1.f) * 32767.f));
  return uint32_t(i) & 0xffff;
}

uint32_t unorm8(float v) { return uint32_t(std::lround(std::clamp(v, 0.f, 1.f) * 255.f)); }

float sigmoid(float v) { return 1.f / (1.f + std::exp(-v)); }

// Linear scales, rotation (x, y, z, w), color (0..1), opacity (0..1).
void packSplat(SplatScene& s, size_t i, Vec3 p, Vec3 scale, Quat q, Vec3 color, float opacity) {
  q = q.normalized();
  GpuSplat& g = s.splats[i];
  g.x = p.x;
  g.y = p.y;
  g.z = p.z;
  g.rgba = unorm8(color.x) | unorm8(color.y) << 8 | unorm8(color.z) << 16 | unorm8(opacity) << 24;
  g.q01 = snorm16(q.x) | snorm16(q.y) << 16;
  g.q23 = snorm16(q.z) | snorm16(q.w) << 16;
  g.s01 = floatToHalf(scale.x) | floatToHalf(scale.y) << 16;
  g.s2 = floatToHalf(scale.z);
  float r = 3.f * std::max(scale.x, std::max(scale.y, scale.z));
  s.weight[i] = r * opacity;
}

void checkCount(uint64_t n) {
  if (n == 0) throw std::runtime_error("The file has no splats.");
  if (n > 50'000'000) throw std::runtime_error("Too many splats (" + std::to_string(n) + ").");
}

// ------------------------------------------------------------------ sources

class FileSource : public ByteSource {
 public:
  explicit FileSource(const std::string& path) {
    f_ = fopen(path.c_str(), "rb");
    if (!f_) throw std::runtime_error("Can't open " + path + ": " + strerror(errno));
    setvbuf(f_, nullptr, _IOFBF, 1 << 20);
    fseeko(f_, 0, SEEK_END);
    size_ = uint64_t(ftello(f_));
    fseeko(f_, 0, SEEK_SET);
  }
  ~FileSource() override { fclose(f_); }
  size_t read(void* dst, size_t n) override {
    size_t r = fread(dst, 1, n, f_);
    if (r == 0 && ferror(f_)) throw std::runtime_error("Read error");
    return r;
  }
  uint64_t size() const override { return size_; }

 private:
  FILE* f_;
  uint64_t size_ = 0;
};

struct Url {
  std::string host, port = "80", path = "/";
};

Url parseUrl(const std::string& url) {
  const std::string pre = "http://";
  if (url.compare(0, pre.size(), pre) != 0) throw std::runtime_error("Only http:// URLs are supported");
  Url u;
  std::string rest = url.substr(pre.size());
  size_t slash = rest.find('/');
  std::string hostport = rest.substr(0, slash);
  if (slash != std::string::npos) u.path = rest.substr(slash);
  size_t colon = hostport.rfind(':');
  if (colon != std::string::npos) {
    u.host = hostport.substr(0, colon);
    u.port = hostport.substr(colon + 1);
  } else {
    u.host = hostport;
  }
  // Percent-encode anything outside the unreserved set (file names with spaces etc.).
  std::string enc;
  for (unsigned char c : u.path) {
    if (isalnum(c) || strchr("/-._~%?=&", c)) {
      enc += char(c);
    } else {
      char b[4];
      snprintf(b, sizeof b, "%%%02X", c);
      enc += b;
    }
  }
  u.path = enc;
  return u;
}

class HttpSource : public ByteSource {
 public:
  explicit HttpSource(const std::string& url) {
    Url u = parseUrl(url);
    addrinfo hints{}, *res = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(u.host.c_str(), u.port.c_str(), &hints, &res) != 0 || !res)
      throw std::runtime_error("Can't resolve " + u.host);
    for (addrinfo* a = res; a; a = a->ai_next) {
      fd_ = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
      if (fd_ < 0) continue;
      if (connect(fd_, a->ai_addr, a->ai_addrlen) == 0) break;
      close(fd_);
      fd_ = -1;
    }
    freeaddrinfo(res);
    if (fd_ < 0) throw std::runtime_error("Can't connect to " + u.host + ":" + u.port);
    // HTTP/1.0 so the body is never chunked.
    std::string req = "GET " + u.path + " HTTP/1.0\r\nHost: " + u.host + "\r\nUser-Agent: SplatQuest\r\n\r\n";
    if (send(fd_, req.data(), req.size(), 0) != ssize_t(req.size())) throw std::runtime_error("HTTP send failed");
    std::string head;
    char c;
    while (head.size() < 65536 && head.find("\r\n\r\n") == std::string::npos) {
      if (recv(fd_, &c, 1, 0) != 1) throw std::runtime_error("HTTP connection closed");
      head += c;
    }
    int status = 0;
    sscanf(head.c_str(), "HTTP/%*s %d", &status);
    if (status != 200) throw std::runtime_error("HTTP " + std::to_string(status) + " for " + u.path);
    std::string lower = head;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    size_t cl = lower.find("content-length:");
    if (cl != std::string::npos) size_ = strtoull(head.c_str() + cl + 15, nullptr, 10);
  }
  ~HttpSource() override {
    if (fd_ >= 0) close(fd_);
  }
  size_t read(void* dst, size_t n) override {
    ssize_t r = recv(fd_, dst, n, 0);
    if (r < 0) throw std::runtime_error("HTTP read failed");
    return size_t(r);
  }
  uint64_t size() const override { return size_; }

 private:
  int fd_ = -1;
  uint64_t size_ = 0;
};

class GzipSource : public ByteSource {
 public:
  explicit GzipSource(std::unique_ptr<ByteSource> inner) : inner_(std::move(inner)), in_(1 << 16) {
    if (inflateInit2(&z_, 15 + 32) != Z_OK) throw std::runtime_error("zlib init failed");
  }
  ~GzipSource() override { inflateEnd(&z_); }
  size_t read(void* dst, size_t n) override {
    z_.next_out = static_cast<Bytef*>(dst);
    z_.avail_out = uInt(std::min<size_t>(n, 1u << 30));
    while (z_.avail_out > 0 && !done_) {
      if (z_.avail_in == 0) {
        size_t r = inner_->read(in_.data(), in_.size());
        if (r == 0) throw std::runtime_error("Truncated gzip stream");
        z_.next_in = in_.data();
        z_.avail_in = uInt(r);
      }
      int rc = inflate(&z_, Z_NO_FLUSH);
      if (rc == Z_STREAM_END) done_ = true;
      else if (rc != Z_OK) throw std::runtime_error("Corrupt gzip stream");
    }
    return n - z_.avail_out;
  }

 private:
  std::unique_ptr<ByteSource> inner_;
  std::vector<Bytef> in_;
  z_stream z_{};
  bool done_ = false;
};

class CountingSource : public ByteSource {
 public:
  CountingSource(std::unique_ptr<ByteSource> inner, LoadProgress& p) : inner_(std::move(inner)), p_(p) {
    p_.bytesTotal = inner_->size();
  }
  size_t read(void* dst, size_t n) override {
    if (p_.cancel) throw std::runtime_error("Cancelled");
    size_t r = inner_->read(dst, n);
    p_.bytesRead += r;
    return r;
  }
  uint64_t size() const override { return inner_->size(); }

 private:
  std::unique_ptr<ByteSource> inner_;
  LoadProgress& p_;
};

// ------------------------------------------------------------------ PLY

enum class PType { F32, F64, U8, I8, U16, I16, U32, I32 };

struct PlyProp {
  std::string name;
  PType type;
  int offset;
};

int typeSize(PType t) {
  switch (t) {
    case PType::F64: return 8;
    case PType::F32: case PType::U32: case PType::I32: return 4;
    case PType::U16: case PType::I16: return 2;
    default: return 1;
  }
}

PType parseType(const std::string& t) {
  if (t == "float" || t == "float32") return PType::F32;
  if (t == "double" || t == "float64") return PType::F64;
  if (t == "uchar" || t == "uint8") return PType::U8;
  if (t == "char" || t == "int8") return PType::I8;
  if (t == "ushort" || t == "uint16") return PType::U16;
  if (t == "short" || t == "int16") return PType::I16;
  if (t == "uint" || t == "uint32") return PType::U32;
  if (t == "int" || t == "int32") return PType::I32;
  throw std::runtime_error("Unsupported PLY property type " + t);
}

float readProp(const uint8_t* p, PType t) {
  switch (t) {
    case PType::F32: { float v; memcpy(&v, p, 4); return v; }
    case PType::F64: { double v; memcpy(&v, p, 8); return float(v); }
    case PType::U8: return p[0];
    case PType::I8: return int8_t(p[0]);
    case PType::U16: { uint16_t v; memcpy(&v, p, 2); return v; }
    case PType::I16: { int16_t v; memcpy(&v, p, 2); return v; }
    case PType::U32: { uint32_t v; memcpy(&v, p, 4); return float(v); }
    case PType::I32: { int32_t v; memcpy(&v, p, 4); return float(v); }
  }
  return 0;
}

std::unique_ptr<SplatScene> loadPly(ByteSource& src) {
  std::string header;
  char c;
  while (header.size() < 1 << 20) {
    src.readExact(&c, 1);
    header += c;
    if (header.size() >= 11 && header.compare(header.size() - 11, 11, "end_header\n") == 0) break;
  }
  if (header.compare(0, 3, "ply") != 0) throw std::runtime_error("Not a PLY file");
  if (header.find("format binary_little_endian") == std::string::npos)
    throw std::runtime_error("Only binary little-endian PLY files are supported");

  uint64_t count = 0;
  int stride = 0;
  std::vector<PlyProp> props;
  bool inVertex = false, vertexSeen = false, chunked = false;
  size_t pos = 0;
  while (pos < header.size()) {
    size_t eol = header.find('\n', pos);
    std::string line = header.substr(pos, eol - pos);
    pos = eol + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    char a[64], b[64], d[64];
    if (sscanf(line.c_str(), "element %63s %63s", a, b) == 2) {
      inVertex = strcmp(a, "vertex") == 0;
      if (inVertex) {
        count = strtoull(b, nullptr, 10);
        vertexSeen = true;
      } else if (!vertexSeen) {
        if (strcmp(a, "chunk") == 0) chunked = true;
        else throw std::runtime_error(std::string("Unexpected PLY element before vertices: ") + a);
      }
    } else if (inVertex && sscanf(line.c_str(), "property %63s %63s %63s", a, b, d) >= 2) {
      if (strcmp(a, "list") == 0) throw std::runtime_error("PLY list properties are not supported");
      PType t = parseType(a);
      props.push_back({b, t, stride});
      stride += typeSize(t);
    }
  }
  if (chunked) throw std::runtime_error("Compressed PLY (SuperSplat) isn't supported yet; export a regular PLY or SPZ.");
  checkCount(count);
  auto idx = [&](const char* n) -> int {
    for (size_t i = 0; i < props.size(); i++)
      if (props[i].name == n) return int(i);
    return -1;
  };
  int ix = idx("x"), iy = idx("y"), iz = idx("z");
  if (ix < 0 || iy < 0 || iz < 0) throw std::runtime_error("PLY has no x/y/z");
  int dc[3] = {idx("f_dc_0"), idx("f_dc_1"), idx("f_dc_2")};
  int rgb[3] = {idx("red"), idx("green"), idx("blue")};
  int iop = idx("opacity");
  int sc[3] = {idx("scale_0"), idx("scale_1"), idx("scale_2")};
  int rot[4] = {idx("rot_0"), idx("rot_1"), idx("rot_2"), idx("rot_3")};
  bool isGauss = sc[0] >= 0 && sc[1] >= 0 && sc[2] >= 0 && rot[0] >= 0 && rot[1] >= 0 && rot[2] >= 0 && rot[3] >= 0;
  bool hasDc = dc[0] >= 0 && dc[1] >= 0 && dc[2] >= 0;

  auto scene = std::make_unique<SplatScene>();
  scene->splats.resize(count);
  scene->weight.resize(count);
  const size_t BATCH = 8192;
  std::vector<uint8_t> buf(BATCH * stride);
  auto get = [&](const uint8_t* v, int i) { return readProp(v + props[i].offset, props[i].type); };
  for (uint64_t done = 0; done < count;) {
    size_t n = size_t(std::min<uint64_t>(BATCH, count - done));
    src.readExact(buf.data(), n * stride);
    for (size_t k = 0; k < n; k++) {
      const uint8_t* v = buf.data() + k * stride;
      Vec3 p(get(v, ix), get(v, iy), get(v, iz));
      Vec3 color(0.7f, 0.7f, 0.7f);
      if (hasDc) {
        color = Vec3(0.5f + SH_C0 * get(v, dc[0]), 0.5f + SH_C0 * get(v, dc[1]), 0.5f + SH_C0 * get(v, dc[2]));
      } else if (rgb[0] >= 0 && rgb[1] >= 0 && rgb[2] >= 0) {
        float div = props[rgb[0]].type == PType::U8 ? 255.f : 1.f;
        color = Vec3(get(v, rgb[0]) / div, get(v, rgb[1]) / div, get(v, rgb[2]) / div);
      }
      float opacity = iop >= 0 ? sigmoid(get(v, iop)) : 1.f;
      Vec3 scale(0.01f, 0.01f, 0.01f);
      Quat q;
      if (isGauss) {
        scale = Vec3(std::exp(get(v, sc[0])), std::exp(get(v, sc[1])), std::exp(get(v, sc[2])));
        q = Quat(get(v, rot[1]), get(v, rot[2]), get(v, rot[3]), get(v, rot[0]));  // file order is w, x, y, z
      }
      packSplat(*scene, done + k, p, scale, q, color, opacity);
    }
    done += n;
  }
  return scene;
}

// ------------------------------------------------------------------ SPZ (Niantic)

std::unique_ptr<SplatScene> loadSpzStream(ByteSource& src) {
  struct {
    uint32_t magic, version, numPoints;
    uint8_t shDegree, fractionalBits, flags, reserved;
  } h;
  static_assert(sizeof(h) == 16, "spz header");
  src.readExact(&h, sizeof h);
  if (h.magic != 0x5053474e) throw std::runtime_error("Not an SPZ file");
  if (h.version < 1 || h.version > 3) throw std::runtime_error("Unsupported SPZ version " + std::to_string(h.version));
  uint64_t n = h.numPoints;
  checkCount(n);

  std::vector<Vec3> pos(n);
  if (h.version == 1) {
    std::vector<uint16_t> hp(n * 3);
    src.readExact(hp.data(), hp.size() * 2);
    auto halfToFloat = [](uint16_t v) {
      uint32_t s = (v & 0x8000u) << 16, e = (v >> 10) & 0x1f, m = v & 0x3ff, x;
      if (e == 0) {
        float f = std::ldexp(float(m), -24);
        return s ? -f : f;
      }
      x = s | ((e + 112) << 23) | (m << 13);
      float f;
      memcpy(&f, &x, 4);
      return f;
    };
    for (uint64_t i = 0; i < n; i++) pos[i] = Vec3(halfToFloat(hp[i * 3]), halfToFloat(hp[i * 3 + 1]), halfToFloat(hp[i * 3 + 2]));
  } else {
    std::vector<uint8_t> fp(n * 9);
    src.readExact(fp.data(), fp.size());
    float s = 1.f / float(1 << h.fractionalBits);
    for (uint64_t i = 0; i < n; i++) {
      float v[3];
      for (int k = 0; k < 3; k++) {
        const uint8_t* b = &fp[i * 9 + k * 3];
        int32_t f = b[0] | b[1] << 8 | b[2] << 16;
        if (f & 0x800000) f |= int32_t(0xff000000);
        v[k] = float(f) * s;
      }
      pos[i] = Vec3(v[0], v[1], v[2]);
    }
  }
  std::vector<uint8_t> alpha(n), color(n * 3), scale(n * 3);
  src.readExact(alpha.data(), n);
  src.readExact(color.data(), n * 3);
  src.readExact(scale.data(), n * 3);
  int rotBytes = h.version >= 3 ? 4 : 3;
  std::vector<uint8_t> rot(n * rotBytes);
  src.readExact(rot.data(), rot.size());
  // Higher SH bands follow; not used (band 0 only).

  auto scene = std::make_unique<SplatScene>();
  scene->splats.resize(n);
  scene->weight.resize(n);
  for (uint64_t i = 0; i < n; i++) {
    Quat q;
    if (rotBytes == 3) {
      const uint8_t* r = &rot[i * 3];
      Vec3 xyz(r[0] / 127.5f - 1, r[1] / 127.5f - 1, r[2] / 127.5f - 1);
      q = Quat(xyz.x, xyz.y, xyz.z, std::sqrt(std::max(0.f, 1 - dot(xyz, xyz))));
    } else {
      const uint8_t* r = &rot[i * 4];
      uint32_t comp = r[0] | r[1] << 8 | r[2] << 16 | uint32_t(r[3]) << 24;
      int largest = int(comp >> 30);
      float c[4], sum = 0;
      for (int k = 3; k >= 0; k--) {
        if (k == largest) continue;
        uint32_t mag = comp & 511u, neg = (comp >> 9) & 1u;
        comp >>= 10;
        c[k] = 0.70710678f * float(mag) / 511.f * (neg ? -1.f : 1.f);
        sum += c[k] * c[k];
      }
      c[largest] = std::sqrt(std::max(0.f, 1 - sum));
      q = Quat(c[0], c[1], c[2], c[3]);
    }
    const uint8_t* col = &color[i * 3];
    Vec3 rgb;
    float* out = &rgb.x;
    for (int k = 0; k < 3; k++) out[k] = 0.5f + SH_C0 * ((col[k] / 255.f - 0.5f) / 0.15f);
    const uint8_t* s = &scale[i * 3];
    Vec3 sc(std::exp(s[0] / 16.f - 10), std::exp(s[1] / 16.f - 10), std::exp(s[2] / 16.f - 10));
    // SPZ is stored right-up-back; convert to the right-down-forward convention of 3DGS PLY files
    // (a 180 degree turn about X), so the same "flip" setting applies to both.
    Vec3 p = pos[i];
    packSplat(*scene, i, Vec3(p.x, -p.y, -p.z), sc, Quat(q.x, -q.y, -q.z, q.w), rgb, alpha[i] / 255.f);
  }
  return scene;
}

// ------------------------------------------------------------------ .splat (antimatter15)

std::unique_ptr<SplatScene> loadDotSplat(ByteSource& src, uint64_t size) {
  if (size == 0 || size % 32) throw std::runtime_error(".splat files must have a known size that is a multiple of 32");
  uint64_t n = size / 32;
  checkCount(n);
  auto scene = std::make_unique<SplatScene>();
  scene->splats.resize(n);
  scene->weight.resize(n);
  std::vector<uint8_t> buf(32 * 8192);
  for (uint64_t done = 0; done < n;) {
    size_t k = size_t(std::min<uint64_t>(8192, n - done));
    src.readExact(buf.data(), k * 32);
    for (size_t j = 0; j < k; j++) {
      const uint8_t* v = &buf[j * 32];
      float f[6];
      memcpy(f, v, 24);
      const uint8_t* c = v + 24;
      const uint8_t* r = v + 28;
      Quat q((r[1] - 128) / 128.f, (r[2] - 128) / 128.f, (r[3] - 128) / 128.f, (r[0] - 128) / 128.f);
      packSplat(*scene, done + j, Vec3(f[0], f[1], f[2]), Vec3(f[3], f[4], f[5]), q,
                Vec3(c[0] / 255.f, c[1] / 255.f, c[2] / 255.f), c[3] / 255.f);
    }
    done += k;
  }
  return scene;
}

bool endsWith(const std::string& s, const char* suffix) {
  size_t n = strlen(suffix);
  if (s.size() < n) return false;
  for (size_t i = 0; i < n; i++)
    if (tolower(s[s.size() - n + i]) != suffix[i]) return false;
  return true;
}

float estimateFloor(std::vector<float>& ys) {  // ys sorted ascending
  float lo = ys[size_t(ys.size() * 0.01)], hi = ys[size_t(ys.size() * 0.99)];
  float top = lo + (hi - lo) * 0.4f;
  const float BIN = 0.05f;
  std::vector<int> bins(std::max<size_t>(1, size_t(std::ceil((top - lo) / BIN))));
  for (float y : ys)
    if (y >= lo && y < top) bins[std::min(bins.size() - 1, size_t((y - lo) / BIN))]++;
  size_t best = 0;
  for (size_t i = 1; i < bins.size(); i++)
    if (bins[i] > bins[best]) best = i;
  return lo + (float(best) + 0.5f) * BIN;
}

}  // namespace

void ByteSource::readExact(void* dst, size_t n) {
  auto* p = static_cast<uint8_t*>(dst);
  while (n) {
    size_t r = read(p, n);
    if (r == 0) throw std::runtime_error("Unexpected end of file");
    p += r;
    n -= r;
  }
}

std::unique_ptr<ByteSource> openFile(const std::string& path) { return std::make_unique<FileSource>(path); }
std::unique_ptr<ByteSource> openHttp(const std::string& url) { return std::make_unique<HttpSource>(url); }
std::unique_ptr<ByteSource> openGzip(std::unique_ptr<ByteSource> inner) { return std::make_unique<GzipSource>(std::move(inner)); }

std::unique_ptr<SplatScene> loadScene(const std::string& name, std::unique_ptr<ByteSource> raw, LoadProgress& progress) {
  uint64_t size = raw->size();
  auto src = std::make_unique<CountingSource>(std::move(raw), progress);
  std::unique_ptr<SplatScene> scene;
  if (endsWith(name, ".ply")) {
    scene = loadPly(*src);
  } else if (endsWith(name, ".spz")) {
    GzipSource gz(std::move(src));
    scene = loadSpzStream(gz);
  } else if (endsWith(name, ".splat")) {
    scene = loadDotSplat(*src, size);
  } else {
    throw std::runtime_error("Unsupported file type: " + name);
  }
  scene->name = name;
  scene->bytes = size;
  computeStats(*scene);
  return scene;
}

void computeStats(SplatScene& s) {
  size_t n = s.splats.size();
  size_t stride = std::max<size_t>(1, n / 200000);
  std::vector<float> xs, ys, zs;
  for (size_t i = 0; i < n; i += stride) {
    xs.push_back(s.splats[i].x);
    ys.push_back(s.splats[i].y);
    zs.push_back(s.splats[i].z);
  }
  auto q = [](std::vector<float>& v, float f) { return v[std::min(v.size() - 1, size_t(v.size() * f))]; };
  std::sort(xs.begin(), xs.end());
  std::sort(ys.begin(), ys.end());
  std::sort(zs.begin(), zs.end());
  s.stats.lo = Vec3(q(xs, 0.05f), q(ys, 0.05f), q(zs, 0.05f));
  s.stats.hi = Vec3(q(xs, 0.95f), q(ys, 0.95f), q(zs, 0.95f));
  s.stats.floorUp = estimateFloor(ys);
  std::vector<float> flipped(ys.rbegin(), ys.rend());
  for (float& y : flipped) y = -y;
  s.stats.floorFlipped = estimateFloor(flipped);
}

std::string httpGetText(const std::string& url) {
  HttpSource src(url);
  std::string out;
  char buf[16384];
  for (size_t r; (r = src.read(buf, sizeof buf)) > 0;) {
    out.append(buf, r);
    if (out.size() > (16u << 20)) throw std::runtime_error("Response too large");
  }
  return out;
}

bool raycastSplats(const SplatScene& scene, const Mat4& model, Vec3 origin, Vec3 dir, Vec3& hit) {
  Mat4 inv = model.inverseTRS();
  Vec3 o = inv.point(origin), d = normalize(inv.dir(dir));
  float best = 1e30f;
  for (const GpuSplat& sp : scene.splats) {
    if ((sp.rgba >> 24) < 100) continue;
    Vec3 p(sp.x, sp.y, sp.z);
    float t = dot(p - o, d);
    if (t <= 0.05f || t >= best) continue;
    Vec3 q = o + d * t - p;
    float tol = 0.02f + 0.008f * t;  // scene units; wider further out
    if (dot(q, q) < tol * tol) best = t;
  }
  if (best > 1e29f) return false;
  hit = model.point(o + d * best);
  return true;
}
