#include "source.h"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static AkRemote remote;
void ak_set_remote(const AkRemote *r) { remote = *r; }

std::unique_ptr<File> File::open(const char *path, bool write) {
  auto f = std::make_unique<File>();
  if (!strncmp(path, "net:", 4)) {
    if (write || !remote.open || !(f->remote_ = remote.open(path, &f->size_))) return nullptr;
    return f;
  }
  if (!strncmp(path, "fd:", 3)) f->fd_ = dup(atoi(path + 3));
  else f->fd_ = ::open(path, (write ? O_RDWR : O_RDONLY) | O_CLOEXEC);
  struct stat st;
  if (f->fd_ < 0 || fstat(f->fd_, &st) || S_ISDIR(st.st_mode)) return nullptr;
  if (write && (fcntl(f->fd_, F_GETFL) & O_ACCMODE) == O_RDONLY) return nullptr;
  f->size_ = st.st_size;
  return f;
}
File::~File() {
  if (fd_ >= 0) close(fd_);
  if (remote_) remote.close(remote_);
}
static int readAll(int fd, int64_t at, uint8_t *to, int n) {
  int got = 0;
  while (got < n) {
    const ssize_t r = pread(fd, to + got, n - got, at + got);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    got += (int)r;
  }
  return got;
}
bool File::slow() const { return remote_ && !remote.complete(remote_); }
int File::fill(int64_t at, uint8_t *to, int n) {
  // За кінець файлу мережа не питає: там нічого не з’явиться.
  return remote_ ? remote.read(remote_, at, to, (int)std::min<int64_t>(n, size_ - at)) : readAll(fd_, at, to, n);
}
int File::readSome(int64_t at, void *to, int n) {
  if (at < 0 || n <= 0 || at >= size_) return 0;
  if (n > 32768) return fill(at, (uint8_t *)to, n);
  if (windowAt_ < 0 || at < windowAt_ || at + std::min<int64_t>(n, size_ - at) > windowAt_ + (int64_t)window_.size()) {
    window_.resize(65536);
    windowAt_ = at;
    window_.resize(fill(at, window_.data(), 65536));
  }
  const int have = (int)std::min<int64_t>(n, windowAt_ + (int64_t)window_.size() - at);
  if (have <= 0) return 0;
  memcpy(to, window_.data() + (at - windowAt_), have);
  return have;
}
bool File::readAt(int64_t at, void *to, int n) { return readSome(at, to, n) == n; }
Bytes File::part(int64_t at, int64_t n, int64_t limit) {
  Bytes out;
  if (at < 0 || n <= 0 || n > limit || at > size_ - n) return out;
  out.resize(n);
  if (fill(at, out.data(), (int)n) != n) out.clear();
  return out;
}
Bytes File::all(int64_t limit) { return part(0, size_, std::min<int64_t>(limit, 1 << 30)); }

bool File::writeAt(int64_t at, const void *from, size_t n) {
  windowAt_ = -1;
  for (size_t done = 0; done < n;) {
    const ssize_t r = pwrite(fd_, (const uint8_t *)from + done, n - done, at + done);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    done += r;
  }
  size_ = std::max<int64_t>(size_, at + (int64_t)n);
  return true;
}
bool File::splice(int64_t at, int64_t old, const Bytes &with) {
  const int64_t shift = (int64_t)with.size() - old, tail = size_ - at - old;
  if (at < 0 || old < 0 || tail < 0) return false;
  Bytes buf((size_t)std::min<int64_t>(1 << 20, std::max<int64_t>(1, tail)));
  if (shift > 0) {
    // Спершу місце: якщо памʼяті не вистачить, файл лишиться цілим.
    const int64_t was = size_;
    if (tail == 0 ? false : ftruncate(fd_, size_ + shift) != 0) return false;
    size_ = std::max(size_, was + (tail ? shift : 0));
    for (int64_t left = tail; left > 0;) {
      const int n = (int)std::min<int64_t>(left, (int64_t)buf.size());
      left -= n;
      if (readAll(fd_, at + old + left, buf.data(), n) != n || !writeAt(at + old + left + shift, buf.data(), n)) return false;
    }
  } else if (shift < 0) {
    for (int64_t done = 0; done < tail;) {
      const int n = (int)std::min<int64_t>(tail - done, (int64_t)buf.size());
      if (readAll(fd_, at + old + done, buf.data(), n) != n || !writeAt(at + old + done + shift, buf.data(), n)) return false;
      done += n;
    }
    if (ftruncate(fd_, size_ + shift)) return false;
    size_ += shift;
  }
  windowAt_ = -1;
  return with.empty() || writeAt(at, with.data(), with.size());
}

std::string extensionOf(const char *path, const char *name) {
  std::string s = name && *name ? name : path;
  size_t dot = s.rfind('.');
  if (dot == std::string::npos || s.find('/', dot) != std::string::npos) return "";
  s = s.substr(dot + 1);
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
  return s;
}
