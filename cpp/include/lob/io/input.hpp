#pragma once
// Input sources for the parser: a memory-mapped uncompressed file, and a
// streaming reader for .gz files (zlib) that reassembles messages split across
// read chunks.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "lob/itch/parser.hpp"

namespace lob::io {

class MappedFile {
 public:
  explicit MappedFile(const std::string& path) {
    fd_ = ::open(path.c_str(), O_RDONLY);
    if (fd_ < 0) throw std::runtime_error("open failed: " + path);
    struct stat st{};
    if (::fstat(fd_, &st) != 0) throw std::runtime_error("fstat failed: " + path);
    size_ = static_cast<size_t>(st.st_size);
    if (size_ == 0) return;
    void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd_, 0);
    if (p == MAP_FAILED) throw std::runtime_error("mmap failed: " + path);
    data_ = static_cast<const uint8_t*>(p);
    ::madvise(p, size_, MADV_SEQUENTIAL);
  }
  ~MappedFile() {
    if (data_) ::munmap(const_cast<uint8_t*>(data_), size_);
    if (fd_ >= 0) ::close(fd_);
  }
  MappedFile(const MappedFile&) = delete;
  MappedFile& operator=(const MappedFile&) = delete;

  const uint8_t* data() const { return data_; }
  size_t size() const { return size_; }

  // Touch every page so a following timed run measures parsing, not page
  // faults or disk reads. Returns a value so the loop is not optimised away.
  uint64_t prefault() const {
    uint64_t acc = 0;
    const long page = ::sysconf(_SC_PAGESIZE);
    for (size_t i = 0; i < size_; i += static_cast<size_t>(page)) acc += data_[i];
    return acc;
  }

 private:
  int fd_ = -1;
  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
};

// Pull bytes from `read(buf, cap) -> n` (n == 0 at EOF) in chunks of `chunk`
// bytes and feed complete messages to the parser. A message split across two
// reads is carried over. Returns the aggregate result; status is kOk only if
// the stream ended exactly on a message boundary.
template <class Reader, class Handler>
itch::ParseResult parse_stream(Reader&& read, Handler& h, size_t chunk = size_t{1} << 22) {
  std::vector<uint8_t> buf(chunk + 70000);  // room for carry-over (max msg 2+65535)
  size_t have = 0;
  itch::ParseResult total;
  for (;;) {
    const size_t n = read(buf.data() + have, buf.size() - have);
    have += n;
    const itch::ParseResult r = itch::parse(buf.data(), have, h);
    total.messages += r.messages;
    total.consumed += r.consumed;
    if (r.status == itch::ParseStatus::kUnknownType || r.status == itch::ParseStatus::kBadLength) {
      total.status = r.status;
      total.bad_type = r.bad_type;
      total.bad_length = r.bad_length;
      return total;
    }
    std::memmove(buf.data(), buf.data() + r.consumed, have - r.consumed);
    have -= r.consumed;
    if (n == 0) {
      total.status = have == 0 ? itch::ParseStatus::kOk : itch::ParseStatus::kNeedMoreData;
      return total;
    }
  }
}

template <class Handler>
itch::ParseResult parse_gz_file(const std::string& path, Handler& h) {
  gzFile f = ::gzopen(path.c_str(), "rb");
  if (!f) throw std::runtime_error("gzopen failed: " + path);
  ::gzbuffer(f, 1u << 20);
  auto reader = [&](uint8_t* dst, size_t cap) -> size_t {
    const unsigned want = static_cast<unsigned>(cap > (1u << 30) ? (1u << 30) : cap);
    const int n = ::gzread(f, dst, want);
    if (n < 0) {
      int err = 0;
      const char* msg = ::gzerror(f, &err);
      throw std::runtime_error(std::string("gzread failed: ") + msg);
    }
    return static_cast<size_t>(n);
  };
  itch::ParseResult r = parse_stream(reader, h);
  // zlib reports a truncated or corrupt stream via gzerror (e.g. Z_BUF_ERROR
  // "unexpected end of file"), not via gzread's return value; check it so a
  // download cut off at a message boundary can't pass as a complete file.
  int err = Z_OK;
  const char* msg = ::gzerror(f, &err);
  const std::string emsg = msg ? msg : "";
  ::gzclose(f);
  if (err != Z_OK) throw std::runtime_error("gzip stream error: " + emsg);
  return r;
}

template <class Handler>
itch::ParseResult parse_file(const std::string& path, Handler& h) {
  if (path.size() > 3 && path.compare(path.size() - 3, 3, ".gz") == 0) return parse_gz_file(path, h);
  MappedFile mf(path);
  itch::ParseResult r = itch::parse(mf.data(), mf.size(), h);
  if (r.status == itch::ParseStatus::kNeedMoreData && r.consumed == mf.size())
    r.status = itch::ParseStatus::kOk;
  return r;
}

}  // namespace lob::io
