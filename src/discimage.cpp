#include "discimage.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "libchdr/chd.h"
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <unistd.h>
#endif

#if defined(_MSC_VER)
#define ISO_FOPEN fopen
#define ISO_FSEEK(f, off, w) _fseeki64(f, (__int64)(off), w)
#elif defined(__i386__) || defined(_M_IX86)
#define ISO_FOPEN fopen64
#define ISO_FSEEK(f, off, w) fseeko64(f, (off64_t)(off), w)
#else
#define ISO_FOPEN fopen
#define ISO_FSEEK(f, off, w) fseeko(f, (off_t)(off), w)
#endif

#ifdef __EMSCRIPTEN__
// The WebAssembly build (docs/wasm-port.md) keeps its files in memory, where
// a disc image must not go: a phone has not got 700 MB to spare. A plain
// image is therefore read where it lies, piece by piece, by JavaScript on the
// calling thread: under node from the real file of that name, in a page by
// HTTP range requests to that path. Both return -1 for a path that is not theirs.
EM_JS(double, NuanceDiscSize, (const char *path), {
  var name = UTF8ToString(path);
  var discs = Module.nuanceDiscs || (Module.nuanceDiscs = {});
  if(discs[name]) return discs[name].size;
  try
  {
    if(typeof process !== 'undefined' && process.versions && process.versions.node)
    {
      var fs = require('fs');
      var fd = fs.openSync(name, 'r');
      discs[name] = { fd: fd, size: fs.fstatSync(fd).size };
    }
    else
    {
      if(name.indexOf('/disc/') !== 0) return -1;
      var request = new XMLHttpRequest();
      request.open('HEAD', name.substr(1), false);
      request.send();
      if(request.status !== 200) return -1;
      discs[name] = { url: name.substr(1), size: Number(request.getResponseHeader('Content-Length')) };
    }
  }
  catch(e) { return -1; }
  return discs[name].size;
});

EM_JS(int, NuanceDiscRead, (const char *path, double offset, void *dst, int size), {
  var disc = Module.nuanceDiscs[UTF8ToString(path)];
  try
  {
    if(disc.fd !== undefined)
    {
      var chunk = Buffer.alloc(size);
      var got = require('fs').readSync(disc.fd, chunk, 0, size, offset);
      new Uint8Array(wasmMemory.buffer, dst, got).set(chunk.subarray(0, got));
      return got;
    }
    var request = new XMLHttpRequest();
    request.open('GET', disc.url, false);
    request.responseType = 'arraybuffer';
    request.setRequestHeader('Range', 'bytes=' + offset + '-' + (offset + size - 1));
    request.send();
    if(request.status !== 206 && request.status !== 200) return -1;
    var bytes = new Uint8Array(request.response);
    if(request.status === 200) bytes = bytes.subarray(offset, offset + size); // a server that ignores ranges
    new Uint8Array(wasmMemory.buffer, dst, bytes.length).set(bytes);
    return bytes.length;
  }
  catch(e) { return -1; }
});

namespace {
class HostImage final : public DiscImage
{
public:
  HostImage(const char* const p, const uint64_t s) : path(p), size(s) {}

  size_t read(const uint64_t offset, void* const dst, size_t count) override
  {
    if (offset >= size) return 0;
    if (count > size - offset) count = (size_t)(size - offset);
    NuanceDiscSize(path.c_str()); // opens it on this thread, if it has not been
    // An app that has just come back to the front may still be opening its server.
    int got = -1;
    for (int tries = 0; tries < 40 && (got = NuanceDiscRead(path.c_str(), (double)offset, dst, (int)count)) < 0; tries++) usleep(250000);
    if (got < 0) { bad = true; return 0; }
    return (size_t)got;
  }

  bool failed() const override { return bad; }

private:
  const std::string path;
  const uint64_t size;
  std::atomic<bool> bad{false};
};

// The same as a file libchdr can read from. It asks for a hunk at a time, a few
// kilobytes, and each question of the host costs far more than the bytes do, so
// more is fetched than was asked for. ChdImage's lock covers this.
struct HostFile
{
  HostFile(const char* const path, const uint64_t s) : image(path, s), size(s) {}
  HostImage image;
  const uint64_t size;
  uint64_t at = 0, from = 0;
  std::vector<uint8_t> ahead;
  static constexpr size_t kAhead = 256 * 1024;

  static uint64_t Size(void* const file) { return ((HostFile*)file)->size; }
  static int Close(void* const file) { delete (HostFile*)file; return 0; }
  static int Seek(void* const file, const int64_t offset, const int whence)
  {
    HostFile& f = *(HostFile*)file;
    f.at = (whence == SEEK_SET ? 0 : whence == SEEK_CUR ? f.at : f.size) + offset;
    return 0;
  }
  static size_t Read(void* const dst, const size_t unit, const size_t count, void* const file)
  {
    HostFile& f = *(HostFile*)file;
    const size_t wanted = unit * count;
    if (wanted == 0) return 0;
    if (f.at < f.from || f.at + wanted > f.from + f.ahead.size()) {
      f.ahead.resize(std::max(wanted, kAhead));
      f.from = f.at;
      f.ahead.resize(f.image.read(f.at, f.ahead.data(), f.ahead.size()));
    }
    const size_t got = std::min(wanted, f.ahead.size());
    memcpy(dst, f.ahead.data() + (f.at - f.from), got);
    f.at += got;
    return got / unit;
  }
};
const core_file_callbacks hostFileCalls = { HostFile::Size, HostFile::Read, HostFile::Close, HostFile::Seek };
}
#endif

namespace {

class PlainImage final : public DiscImage
{
public:
  explicit PlainImage(FILE* const f) : fp(f) {}
  ~PlainImage() override { fclose(fp); }

  size_t read(const uint64_t offset, void* const dst, const size_t size) override
  {
    const std::lock_guard<std::mutex> lock(mutex);
    if (ISO_FSEEK(fp, offset, SEEK_SET) != 0) { bad = true; return 0; }
    const size_t got = fread(dst, 1, size, fp);
    if (got != size && ferror(fp)) { bad = true; clearerr(fp); }
    return got;
  }

  bool failed() const override { return bad; }

private:
  FILE* const fp;
  std::mutex mutex;
  std::atomic<bool> bad{false};
};

// NUON discs are single-track DVDs, so a CHD made with "chdman createdvd"
// decompresses straight to the plain image, a hunk at a time.
//
// One made with "chdman createcd" is laid out differently, and people do make
// them that way from NUON images: every sector is a 2448-byte CD frame (2352
// bytes of sector, then 96 of subcode), with the 2048 bytes of data either at
// the start of the frame (a "cooked" MODE1 track, which is what createcd makes
// from an .iso) or after a 16-byte header (raw MODE1), or a 24-byte one (raw
// MODE2 form 1). The raw kinds are recognised by their sync pattern.
class ChdImage final : public DiscImage
{
public:
  static std::shared_ptr<ChdImage> Open(const char* const path)
  {
    chd_file* chd = nullptr;
#ifdef __EMSCRIPTEN__
    // A failed open closes the file.
    const chd_error err = chd_open_core_file_callbacks(&hostFileCalls, new HostFile(path, (uint64_t)NuanceDiscSize(path)), CHD_OPEN_READ, nullptr, &chd);
#else
    const chd_error err = chd_open(path, CHD_OPEN_READ, nullptr, &chd);
#endif
    if (err != CHDERR_NONE) {
      fprintf(stderr, "chd_open(%s) failed: %s\n", path, chd_error_string(err));
      return nullptr;
    }
    const chd_header* const hdr = chd_get_header(chd);
    if (!hdr || hdr->hunkbytes == 0 || hdr->logicalbytes == 0) {
      fprintf(stderr, "chd_get_header(%s) returned an unusable header\n", path);
      chd_close(chd);
      return nullptr;
    }
    return std::make_shared<ChdImage>(chd, *hdr);
  }

  ChdImage(chd_file* const file, const chd_header& hdr)
    : chd(file), hunkBytes(hdr.hunkbytes), hunkCount(hdr.hunkcount),
      cdFrames(hdr.unitbytes == kCdFrame && (hdr.hunkbytes % kCdFrame) == 0),
      imageSize(cdFrames ? hdr.logicalbytes / kCdFrame * kSector : hdr.logicalbytes) {}
  ~ChdImage() override { chd_close(chd); }

  size_t read(uint64_t offset, void* const dst, const size_t size) override
  {
    uint8_t* const out = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < size && offset < imageSize) {
      uint64_t hunk;
      size_t at, run; // where in the hunk, and how much is in one piece there
      if (cdFrames) {
        const uint64_t sector = offset / kSector;
        const uint32_t perHunk = hunkBytes / kCdFrame;
        hunk = sector / perHunk;
        at = (size_t)(sector % perHunk) * kCdFrame;
        run = kSector - (size_t)(offset % kSector);
      } else {
        hunk = offset / hunkBytes;
        at = (size_t)(offset % hunkBytes);
        run = hunkBytes - at;
      }
      run = (size_t)std::min<uint64_t>({ run, size - done, imageSize - offset });

      // Locked a hunk at a time, so that a long read ahead does not hold up
      // the emulation thread's own.
      const std::lock_guard<std::mutex> lock(mutex);
      const uint8_t* const data = Hunk(hunk);
      if (!data) { bad = true; break; }
      if (cdFrames)
        at += DataInFrame(data + at) + (size_t)(offset % kSector);
      memcpy(out + done, data + at, run);
      done += run;
      offset += run;
    }
    return done;
  }

  bool failed() const override { return bad; }

private:
  static constexpr uint32_t kCdFrame = 2448, kSector = 2048;
  static constexpr size_t kCachedHunks = 16;

  struct CachedHunk { uint64_t index; uint64_t lastUse; std::vector<uint8_t> data; };

  static size_t DataInFrame(const uint8_t* const frame)
  {
    static const uint8_t sync[12] = { 0x00,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x00 };
    return memcmp(frame, sync, sizeof(sync)) != 0 ? 0 : (frame[15] == 2 ? 24 : 16);
  }

  // The hunk decompressed, from the cache if it is there; null if it cannot be
  // read. Call with the mutex held; the pointer is good until it is let go.
  const uint8_t* Hunk(const uint64_t index)
  {
    if (index >= hunkCount) return nullptr;
    for (CachedHunk& h : cache)
      if (h.index == index) { h.lastUse = ++useCount; return h.data.data(); }

    if (cache.size() < kCachedHunks)
      cache.push_back({ kNoHunk, 0, std::vector<uint8_t>(hunkBytes) });
    CachedHunk& h = *std::min_element(cache.begin(), cache.end(),
      [](const CachedHunk& a, const CachedHunk& b) { return a.lastUse < b.lastUse; });
    h.index = kNoHunk; // in case the read leaves it half written
    h.lastUse = 0;
    const chd_error err = chd_read(chd, (uint32_t)index, h.data.data());
    if (err != CHDERR_NONE) {
      fprintf(stderr, "chd_read(hunk %u) failed: %s\n", (unsigned)index, chd_error_string(err));
      return nullptr;
    }
    h.index = index;
    h.lastUse = ++useCount;
    return h.data.data();
  }

  static constexpr uint64_t kNoHunk = ~0ull;

  chd_file* const chd;
  const uint32_t hunkBytes, hunkCount;
  const bool cdFrames;
  const uint64_t imageSize;
  std::mutex mutex; // libchdr's file handle and the cache
  std::vector<CachedHunk> cache;
  uint64_t useCount = 0;
  std::atomic<bool> bad{false};
};

std::mutex g_openMutex;
std::string g_openPath;
std::shared_ptr<DiscImage> g_openChd;

} // anonymous namespace

std::shared_ptr<DiscImage> OpenDiscImage(const char* const path)
{
  const std::lock_guard<std::mutex> lock(g_openMutex);
  // After a failed read the CHD is opened afresh: a network share that went
  // away and came back leaves the old file handle useless.
  if (g_openChd && !g_openChd->failed() && g_openPath == path)
    return g_openChd;

#ifdef __EMSCRIPTEN__
  {
    const double size = NuanceDiscSize(path);
    if (size >= 0) {
      std::shared_ptr<DiscImage> plain = std::make_shared<HostImage>(path, (uint64_t)size);
      char magic[8] = {};
      if (plain->read(0, magic, sizeof(magic)) != sizeof(magic) || memcmp(magic, "MComprHD", sizeof(magic)) != 0)
        return plain;
      std::shared_ptr<DiscImage> chd = ChdImage::Open(path);
      if (chd) { g_openChd = chd; g_openPath = path; }
      return chd;
    }
  }
#endif

  FILE* const fp = ISO_FOPEN(path, "rb");
  if (!fp) return nullptr;
  char magic[8] = {};
  if (fread(magic, 1, sizeof(magic), fp) != sizeof(magic) || memcmp(magic, "MComprHD", sizeof(magic)) != 0)
    return std::make_shared<PlainImage>(fp);
  fclose(fp);

  std::shared_ptr<DiscImage> chd = ChdImage::Open(path);
  if (chd) {
    g_openChd = chd;
    g_openPath = path;
  }
  return chd;
}

void CloseDiscImage()
{
  const std::lock_guard<std::mutex> lock(g_openMutex);
  g_openChd.reset();
  g_openPath.clear();
}
