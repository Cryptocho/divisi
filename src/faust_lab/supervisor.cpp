#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "internal.hpp"

namespace {
bool resetSigpipe() {
  struct sigaction action {};
  action.sa_handler = SIG_DFL;
  return sigemptyset(&action.sa_mask) == 0 &&
         sigaction(SIGPIPE, &action, nullptr) == 0;
}

struct Reader {
  std::string_view bytes;
  std::size_t at{};
  bool raw(void *out, std::size_t n) {
    if (n > bytes.size() - at)
      return false;
    std::memcpy(out, bytes.data() + at, n);
    at += n;
    return true;
  }
  bool u32(std::uint32_t &v) {
    if (bytes.size() - at < 4)
      return false;
    v = 0;
    for (unsigned i = 0; i < 4; ++i)
      v |= std::uint32_t(static_cast<unsigned char>(bytes[at++])) << (8U * i);
    return true;
  }
  bool u64(std::uint64_t &v) {
    if (bytes.size() - at < 8)
      return false;
    v = 0;
    for (unsigned i = 0; i < 8; ++i)
      v |= std::uint64_t(static_cast<unsigned char>(bytes[at++])) << (8U * i);
    return true;
  }
  bool real(double &v) {
    std::uint64_t b{};
    if (!u64(b))
      return false;
    std::memcpy(&v, &b, 8);
    return std::isfinite(v);
  }
  bool sample(float &v) {
    std::uint32_t b{};
    if (!u32(b))
      return false;
    std::memcpy(&v, &b, 4);
    return std::isfinite(v);
  }
};
struct Writer {
  std::vector<unsigned char> bytes;
  void raw(const void *p, std::size_t n) {
    const auto *b = static_cast<const unsigned char *>(p);
    bytes.insert(bytes.end(), b, b + n);
  }
  void u32(std::uint32_t v) {
    for (unsigned i = 0; i < 4; ++i)
      bytes.push_back(static_cast<unsigned char>(v >> (8U * i)));
  }
  void u64(std::uint64_t v) {
    for (unsigned i = 0; i < 8; ++i)
      bytes.push_back(static_cast<unsigned char>(v >> (8U * i)));
  }
  void real(double v) {
    std::uint64_t b{};
    std::memcpy(&b, &v, 8);
    u64(b);
  }
  void sample(float v) {
    std::uint32_t b{};
    std::memcpy(&b, &v, 4);
    u32(b);
  }
};
struct ControlInput {
  std::string id;
  double value{};
};
bool readAll(std::string &out, std::size_t cap) {
  std::array<char, 8192> b{};
  for (;;) {
    ssize_t n = read(0, b.data(), b.size());
    if (n == 0)
      return true;
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (out.size() > cap - static_cast<std::size_t>(n))
      return false;
    out.append(b.data(), static_cast<std::size_t>(n));
  }
}
bool writeAll(const unsigned char *p, std::size_t n) {
  while (n) {
    ssize_t w = write(1, p, n);
    if (w > 0) {
      p += w;
      n -= static_cast<std::size_t>(w);
    } else if (w < 0 && errno == EINTR)
      continue;
    else
      return false;
  }
  return true;
}
bool limit(int r, rlim_t value) {
  rlimit v{value, value};
  return setrlimit(r, &v) == 0;
}
int launch(const char *path, char *const argv[]) {
  pid_t p = fork();
  if (p < 0)
    return -1;
  if (p == 0) {
    if (!resetSigpipe())
      _exit(126);
    int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null < 0)
      _exit(126);
    dup2(null, 1);
    dup2(null, 2);
    if (null > 2)
      close(null);
    execv(path, argv);
    _exit(127);
  }
  int s{};
  while (waitpid(p, &s, 0) < 0) {
    if (errno == EINTR)
      continue;
    return -1;
  }
  return WIFEXITED(s) ? WEXITSTATUS(s) : 128;
}
bool writeFile(const char *path, std::string_view content) {
  int fd =
      open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0)
    return false;
  std::size_t at = 0;
  while (at < content.size()) {
    ssize_t n = write(fd, content.data() + at, content.size() - at);
    if (n > 0)
      at += static_cast<std::size_t>(n);
    else if (n < 0 && errno == EINTR)
      continue;
    else {
      close(fd);
      return false;
    }
  }
  return close(fd) == 0;
}
bool readFile(const char *path, std::string &content, std::size_t cap) {
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return false;
  std::array<char, 8192> b{};
  for (;;) {
    ssize_t n = read(fd, b.data(), b.size());
    if (n == 0)
      break;
    if (n < 0) {
      if (errno == EINTR)
        continue;
      close(fd);
      return false;
    }
    if (content.size() > cap - static_cast<std::size_t>(n)) {
      close(fd);
      return false;
    }
    content.append(b.data(), static_cast<std::size_t>(n));
  }
  return close(fd) == 0;
}
std::string workerPrefix = R"WPFX(
#include <faust/dsp/dsp.h>
#include <faust/gui/UI.h>
#include <faust/gui/meta.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>
#include <cerrno>
#include <ctime>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
)WPFX";
std::string workerSuffix = R"WSFX(
  namespace {
  struct Param {
    std::string id;
    FAUSTFLOAT *zone{};
    double initial{}, minimum{}, maximum{}, step{};
  };
  struct Control {
    std::string id;
    double value{};
  };
  struct SafeUI final : UI {
    std::vector<Param> params;
    bool invalid{};
    void openTabBox(const char *) override {}
    void openHorizontalBox(const char *) override {}
    void openVerticalBox(const char *) override {}
    void closeBox() override {}
    void addButton(const char *, FAUSTFLOAT *) override { invalid = true; }
    void addCheckButton(const char *, FAUSTFLOAT *) override { invalid = true; }
    void addVerticalSlider(const char *, FAUSTFLOAT *, FAUSTFLOAT, FAUSTFLOAT,
                           FAUSTFLOAT, FAUSTFLOAT) override {
      invalid = true;
    }
    void addHorizontalSlider(const char *n, FAUSTFLOAT *z, FAUSTFLOAT i,
                             FAUSTFLOAT l, FAUSTFLOAT h,
                             FAUSTFLOAT s) override {
      if (!n || !z || params.size() >= 4) {
        invalid = true;
        return;
      }
      params.push_back({n, z, i, l, h, s});
    }
    void addNumEntry(const char *, FAUSTFLOAT *, FAUSTFLOAT, FAUSTFLOAT,
                     FAUSTFLOAT, FAUSTFLOAT) override {
      invalid = true;
    }
    void addHorizontalBargraph(const char *, FAUSTFLOAT *, FAUSTFLOAT,
                               FAUSTFLOAT) override {
      invalid = true;
    }
    void addVerticalBargraph(const char *, FAUSTFLOAT *, FAUSTFLOAT,
                             FAUSTFLOAT) override {
      invalid = true;
    }
    void addSoundfile(const char *, const char *, Soundfile **) override {
      invalid = true;
    }
  };
  struct R {
    const unsigned char *d;
    std::size_t n, a{};
    bool raw(void *p, std::size_t c) {
      if (c > n - a)
        return false;
      std::memcpy(p, d + a, c);
      a += c;
      return true;
    }
    template <class T> bool integer(T &v) {
      static_assert(std::is_unsigned_v<T>);
      unsigned char b[sizeof(T)];
      if (!raw(b, sizeof b))
        return false;
      v = 0;
      for (std::size_t i = 0; i < sizeof(T); ++i)
        v |= T(b[i]) << (i * 8U);
      return true;
    }
    bool real(double &v) {
      std::uint64_t b{};
      if (!integer(b))
        return false;
      std::memcpy(&v, &b, 8);
      return std::isfinite(v);
    }
    bool sample(float &v) {
      std::uint32_t b{};
      if (!integer(b))
        return false;
      std::memcpy(&v, &b, 4);
      return std::isfinite(v);
    }
  };
  struct W {
    std::vector<unsigned char> b;
    void raw(const void *p, std::size_t n) {
      auto *q = static_cast<const unsigned char *>(p);
      b.insert(b.end(), q, q + n);
    }
    template <class T> void integer(T v) {
      static_assert(std::is_unsigned_v<T>);
      for (std::size_t i = 0; i < sizeof(T); ++i)
        b.push_back(static_cast<unsigned char>(v >> (i * 8U)));
    }
    void real(double v) {
      std::uint64_t x{};
      std::memcpy(&x, &v, 8);
      integer(x);
    }
    void sample(float v) {
      std::uint32_t x{};
      std::memcpy(&x, &v, 4);
      integer(x);
    }
  };
  std::uint64_t cpu() {
    timespec t{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t))
      return UINT64_MAX;
    return std::uint64_t(t.tv_sec) * 1000000000ULL + std::uint64_t(t.tv_nsec);
  }
  bool out(const unsigned char *p, std::size_t n) {
    while (n) {
      ssize_t k = write(1, p, n);
      if (k > 0) {
        p += k;
        n -= static_cast<std::size_t>(k);
      } else if (k < 0 && errno == EINTR)
        continue;
      else
        return false;
    }
    return true;
  }
  bool readWorkerInput(std::string &value, std::size_t cap) {
    std::array<char, 8192> buffer{};
    for (;;) {
      ssize_t n = read(0, buffer.data(), buffer.size());
      if (n == 0)
        return true;
      if (n < 0) {
        if (errno == EINTR)
          continue;
        return false;
      }
      if (static_cast<std::size_t>(n) > cap - value.size())
        return false;
      value.append(buffer.data(), static_cast<std::size_t>(n));
    }
  }
  bool installNoForkExecFilter() {
#if defined(__x86_64__)
    constexpr std::uint32_t kNativeAuditArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
    constexpr std::uint32_t kNativeAuditArch = AUDIT_ARCH_AARCH64;
#else
#error Unsupported architecture for the isolated Faust DSP worker
#endif
    sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kNativeAuditArch, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA)),
#ifdef __NR_fork
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_fork, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA)),
#endif
#ifdef __NR_vfork
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_vfork, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA)),
#endif
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_execve, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA)),
#ifdef __NR_clone3
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone3, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA)),
#endif
#ifdef __NR_execveat
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_execveat, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA)),
#endif
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    sock_fprog program{static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0])), filter};
    return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
           prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
  }
  } // namespace
  int main() {
    rlimit z{};
    z = {2, 2};
    if (setrlimit(RLIMIT_CPU, &z))
      return 70;
    z = {128U * 1024U * 1024U, 128U * 1024U * 1024U};
    if (setrlimit(RLIMIT_AS, &z))
      return 70;
    z = {0, 0};
    if (setrlimit(RLIMIT_FSIZE, &z) || setrlimit(RLIMIT_CORE, &z))
      return 70;
    z = {8, 8};
    if (setrlimit(RLIMIT_NOFILE, &z))
      return 70;
    z = {0, 0};
    if (setrlimit(RLIMIT_NPROC, &z))
      return 70;
    z = {8U * 1024U * 1024U, 8U * 1024U * 1024U};
    if (setrlimit(RLIMIT_STACK, &z))
      return 70;
#if defined(SYS_close_range)
    if (syscall(SYS_close_range, 3U, ~0U, 0U))
      return 70;
#else
    return 70;
#endif
    if (!installNoForkExecFilter())
      return 70;
    std::string in;
    if (!readWorkerInput(in, 16U * 1024U * 1024U))
      return 71;
    R r{reinterpret_cast<const unsigned char *>(in.data()), in.size()};
    char magic[4]{};
    std::uint32_t ver{}, sr{}, frames{}, pc{};
    std::uint64_t budget{};
    if (!r.raw(magic, 4) || std::memcmp(magic, "DLFI", 4) || !r.integer(ver) ||
        ver != 1 || !r.integer(sr) || !r.integer(frames) || !r.integer(pc) ||
        !r.integer(budget) || sr < 8000 || sr > 192000 || frames == 0 ||
        frames > 960000 || pc == 0 || pc > 4 || budget == 0 ||
        budget > 1000000000ULL)
      return 71;
    std::vector<Control> controls(pc);
    for (auto &control : controls) {
      std::uint32_t idLength{};
      if (!r.integer(idLength) || idLength == 0 || idLength > 64 ||
          idLength > r.n - r.a)
        return 71;
      control.id.resize(idLength);
      if (!r.raw(control.id.data(), control.id.size()) || !r.real(control.value))
        return 71;
    }
    std::vector<float> left(frames), right(frames);
    for (std::uint32_t i = 0; i < frames; ++i)
      if (!r.sample(left[i]) || !r.sample(right[i]))
        return 71;
    if (r.a != r.n)
      return 71;
    divisi_lab_dsp dsp;
    const int inputCount = dsp.getNumInputs();
    if ((inputCount != 2 && inputCount != 4) || dsp.getNumOutputs() != 2)
      return 72;
    dsp.init(static_cast<int>(sr));
    SafeUI ui;
    dsp.buildUserInterface(&ui);
    if (ui.invalid || ui.params.size() != pc)
      return 72;
    std::vector<bool> matched(pc, false);
    for (auto &param : ui.params) {
      const auto found = std::find_if(
          controls.begin(), controls.end(),
          [&](const auto &control) { return control.id == param.id; });
      if (found == controls.end())
        return 72;
      const std::size_t index =
          static_cast<std::size_t>(found - controls.begin());
      if (matched[index] || !std::isfinite(found->value) ||
          !std::isfinite(param.initial) || !std::isfinite(param.minimum) ||
          !std::isfinite(param.maximum) || !std::isfinite(param.step) ||
          param.minimum >= param.maximum || param.step <= 0 ||
          found->value < param.minimum || found->value > param.maximum)
        return 72;
      matched[index] = true;
      *param.zone = static_cast<FAUSTFLOAT>(found->value);
      if (!std::isfinite(*param.zone))
        return 72;
    }
    if (std::find(matched.begin(), matched.end(), false) != matched.end())
      return 72;
    std::array<std::vector<FAUSTFLOAT>, 4> ins;
    for (auto &v : ins)
      v.resize(frames);
    std::array<std::vector<FAUSTFLOAT>, 2> outs;
    for (auto &v : outs)
      v.resize(frames);
    for (std::uint32_t i = 0; i < frames; ++i) {
      ins[0][i] = left[i];
      ins[1][i] = right[i];
      if (inputCount == 4) {
        ins[2][i] = left[i];
        ins[3][i] = right[i];
      }
    }
    std::array<FAUSTFLOAT *, 4> ip{};
    std::array<FAUSTFLOAT *, 2> op{};
    for (std::size_t i = 0; i < 4; ++i)
      ip[i] = ins[i].data();
    for (std::size_t i = 0; i < 2; ++i)
      op[i] = outs[i].data();
    const auto start = cpu();
    if (start == UINT64_MAX)
      return 70;
    dsp.compute(static_cast<int>(frames), ip.data(), op.data());
    const auto end = cpu();
    if (end == UINT64_MAX || end < start)
      return 70;
    const std::uint64_t elapsed = end - start;
    W w;
    w.raw("DLFO", 4);
    w.integer<std::uint32_t>(1);
    w.integer(elapsed);
    w.integer<std::uint32_t>(static_cast<std::uint32_t>(ui.params.size()));
    w.integer(frames);
    std::string verText = __VERSION__;
    w.integer<std::uint32_t>(static_cast<std::uint32_t>(verText.size()));
    w.raw(verText.data(), verText.size());
    if (elapsed > budget) {
      w.integer<std::uint32_t>(1);
      w.integer<std::uint32_t>(0);
      return out(w.b.data(), w.b.size()) ? 0 : 73;
    }
    for (std::uint32_t i = 0; i < frames; ++i)
      if (!std::isfinite(outs[0][i]) || !std::isfinite(outs[1][i])) {
        w.integer<std::uint32_t>(2);
        w.integer<std::uint32_t>(0);
        return out(w.b.data(), w.b.size()) ? 0 : 73;
      }
    w.integer<std::uint32_t>(0);
    w.integer<std::uint32_t>(0);
    for (const auto &param : ui.params) {
      if (param.id.size() > 64)
        return 72;
      w.integer<std::uint32_t>(static_cast<std::uint32_t>(param.id.size()));
      w.raw(param.id.data(), param.id.size());
      w.real(param.initial);
      w.real(param.minimum);
      w.real(param.maximum);
      w.real(param.step);
      w.real(*param.zone);
    }
    for (std::uint32_t i = 0; i < frames; ++i) {
      w.sample(outs[0][i]);
      w.sample(outs[1][i]);
    }
    return out(w.b.data(), w.b.size()) ? 0 : 73;
  }
)WSFX";

std::string readParentInput() {
  std::string s;
  if (!readAll(s, 16U * 1024U * 1024U))
    return {};
  return s;
}
void envelope(std::uint32_t status, std::string_view faust,
              std::string_view payload = {}) {
  Writer w;
  w.raw("DLFR", 4);
  w.u32(1);
  w.u32(status);
  w.u32(static_cast<std::uint32_t>(faust.size()));
  w.raw(faust.data(), faust.size());
  w.u32(static_cast<std::uint32_t>(payload.size()));
  w.raw(payload.data(), payload.size());
  (void)writeAll(w.bytes.data(), w.bytes.size());
}
} // namespace
int main() {
  if (!divisi::faust_lab_detail::ignoreSigpipe())
    return 70;
  if (!limit(RLIMIT_CPU, 12) || !limit(RLIMIT_AS, 512U * 1024U * 1024U) ||
      !limit(RLIMIT_FSIZE, 32U * 1024U * 1024U) || !limit(RLIMIT_CORE, 0) ||
      !limit(RLIMIT_NOFILE, 16) || !limit(RLIMIT_STACK, 16U * 1024U * 1024U))
    return 70;
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
    return 70;
  std::string raw = readParentInput();
  if (raw.empty())
    return 71;
  Reader r{raw};
  char magic[4]{};
  std::uint32_t ver{}, sourceSize{}, sr{}, frames{}, pc{};
  std::uint64_t budget{};
  if (!r.raw(magic, 4) || std::memcmp(magic, "DLFS", 4) || !r.u32(ver) ||
      ver != 1 || !r.u32(sourceSize) || sourceSize == 0 || sourceSize > 4096 ||
      sourceSize > r.bytes.size() - r.at)
    return 71;
  std::string source(sourceSize, '\0');
  if (!r.raw(source.data(), source.size()) || !r.u32(sr) || !r.u32(frames) ||
      !r.u32(pc) || !r.u64(budget) || sr < 8000 || sr > 192000 || frames == 0 ||
      frames > 960000 || pc == 0 || pc > 4 || budget == 0 ||
      budget > 1000000000ULL)
    return 71;
  std::vector<ControlInput> controls(pc);
  for (std::size_t i = 0; i < controls.size(); ++i) {
    auto &control = controls[i];
    std::uint32_t idLength{};
    if (!r.u32(idLength) || idLength == 0 || idLength > 64 ||
        idLength > r.bytes.size() - r.at)
      return 71;
    control.id.resize(idLength);
    if (!r.raw(control.id.data(), control.id.size()) || !r.real(control.value))
      return 71;
    for (std::size_t prior = 0; prior < i; ++prior)
      if (controls[prior].id == control.id)
        return 71;
  }
  std::vector<float> left(frames), right(frames);
  for (std::uint32_t i = 0; i < frames; ++i)
    if (!r.sample(left[i]) || !r.sample(right[i]))
      return 71;
  if (r.at != r.bytes.size())
    return 71;
  if (!writeFile("/work/source.dsp", source))
    return 72;
  char *faustArgs[] = {const_cast<char *>("/usr/bin/faust"),
                       const_cast<char *>("-lang"),
                       const_cast<char *>("cpp"),
                       const_cast<char *>("-single"),
                       const_cast<char *>("-cn"),
                       const_cast<char *>("divisi_lab_dsp"),
                       const_cast<char *>("-o"),
                       const_cast<char *>("/work/generated.hpp"),
                       const_cast<char *>("/work/source.dsp"),
                       nullptr};
  if (launch("/usr/bin/faust", faustArgs) != 0) {
    envelope(1, {});
    return 0;
  }
  std::string generated;
  if (!readFile("/work/generated.hpp", generated, 2U * 1024U * 1024U)) {
    envelope(1, {});
    return 0;
  }
  constexpr std::string_view vp = "Code generated with Faust ";
  auto va = generated.find(vp);
  if (va == std::string::npos) {
    envelope(1, {});
    return 0;
  }
  va += vp.size();
  auto ve = generated.find(' ', va);
  if (ve == std::string::npos) {
    envelope(1, {});
    return 0;
  }
  std::string version = generated.substr(va, ve - va);
  std::string worker;
  worker.reserve(workerPrefix.size() + generated.size() + workerSuffix.size());
  worker += workerPrefix;
  worker += generated;
  worker += workerSuffix;
  if (!writeFile("/work/worker.cpp", worker)) {
    envelope(2, version);
    return 0;
  }
  char *cxxArgs[] = {const_cast<char *>("/usr/bin/c++"),
                     const_cast<char *>("-std=c++17"),
                     const_cast<char *>("-O1"),
                     const_cast<char *>("-pipe"),
                     const_cast<char *>("-I/usr/include"),
                     const_cast<char *>("/work/worker.cpp"),
                     const_cast<char *>("-o"),
                     const_cast<char *>("/work/dsp"),
                     const_cast<char *>("-Wl,--build-id=none"),
                     nullptr};
  if (launch("/usr/bin/c++", cxxArgs) != 0) {
    envelope(2, version);
    return 0;
  }
  Writer workerInput;
  workerInput.raw("DLFI", 4);
  workerInput.u32(1);
  workerInput.u32(sr);
  workerInput.u32(frames);
  workerInput.u32(pc);
  workerInput.u64(budget);
  for (const auto &control : controls) {
    workerInput.u32(static_cast<std::uint32_t>(control.id.size()));
    workerInput.raw(control.id.data(), control.id.size());
    workerInput.real(control.value);
  }
  for (std::uint32_t i = 0; i < frames; ++i) {
    workerInput.sample(left[i]);
    workerInput.sample(right[i]);
  }
  int inputPipe[2], outputPipe[2];
  if (pipe(inputPipe) || pipe(outputPipe)) {
    envelope(3, version);
    return 0;
  }
  pid_t child = fork();
  if (child < 0) {
    envelope(3, version);
    return 0;
  }
  if (child == 0) {
    if (!resetSigpipe())
      _exit(126);
    dup2(inputPipe[0], 0);
    dup2(outputPipe[1], 1);
    int null = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (null >= 0) {
      dup2(null, 2);
      if (null > 2)
        close(null);
    }
    for (int fd : inputPipe)
      if (fd > 2)
        close(fd);
    for (int fd : outputPipe)
      if (fd > 2)
        close(fd);
    char *args[] = {const_cast<char *>("/work/dsp"), nullptr};
    execv(args[0], args);
    _exit(127);
  }
  close(inputPipe[0]);
  close(outputPipe[1]);
  std::size_t pos = 0;
  bool writeOk = true;
  while (pos < workerInput.bytes.size()) {
    ssize_t n = write(inputPipe[1], workerInput.bytes.data() + pos,
                      workerInput.bytes.size() - pos);
    if (n > 0)
      pos += static_cast<std::size_t>(n);
    else if (n < 0 && errno == EINTR)
      continue;
    else {
      writeOk = false;
      break;
    }
  }
  close(inputPipe[1]);
  std::string output;
  bool readOk = true;
  std::array<char, 8192> buf{};
  for (;;) {
    ssize_t n = read(outputPipe[0], buf.data(), buf.size());
    if (n == 0)
      break;
    if (n < 0) {
      if (errno == EINTR)
        continue;
      readOk = false;
      break;
    }
    if (output.size() > 16U * 1024U * 1024U - static_cast<std::size_t>(n)) {
      readOk = false;
      kill(child, SIGKILL);
      break;
    }
    output.append(buf.data(), static_cast<std::size_t>(n));
  }
  close(outputPipe[0]);
  int status{};
  while (waitpid(child, &status, 0) < 0) {
    if (errno == EINTR)
      continue;
    status = -1;
    break;
  }
  if (!writeOk || !readOk || status < 0 || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0) {
    envelope(3, version);
    return 0;
  }
  envelope(0, version, output);
  return 0;
}
