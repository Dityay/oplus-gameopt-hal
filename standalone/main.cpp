// Standalone gameopt AIDL HAL wired to /proc/game_opt/* kernel nodes.
#include <aidl/vendor/oplus/hardware/gameopt/BnGameOptHalService.h>
#include <aidl/vendor/oplus/hardware/gameopt/IGameCallback.h>
#include <android/binder_auto_utils.h>
#include <android/binder_ibinder.h>
#include <android/log.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

extern "C" {
int AServiceManager_addService(AIBinder* binder, const char* instance);
void ABinderProcess_setThreadPoolMaxThreadCount(uint32_t numThreads);
void ABinderProcess_joinThreadPool(void);
}

using ::aidl::vendor::oplus::hardware::gameopt::BnGameOptHalService;
using ::aidl::vendor::oplus::hardware::gameopt::IGameCallback;

namespace {

constexpr const char* kNodeGamePid = "/proc/game_opt/game_pid";
constexpr const char* kNodeRenderPid = "/proc/game_opt/render_pid";
constexpr const char* kNodeUiAssistThread = "/proc/game_opt/ui_assist_thread";
constexpr const char* kNodeHtbEnable = "/proc/game_opt/task_boost/htb_enable";
constexpr const char* kNodeHtbStrategy = "/proc/game_opt/task_boost/htb_strategy";
constexpr const char* kNodeTargetFps = "/proc/game_opt/task_boost/target_fps";

void writeNode(const char* path, const std::string& val) {
  int fd = ::open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    __android_log_print(ANDROID_LOG_ERROR, "OplusGameopt", "open(%s) failed: %s",
                        path, std::strerror(errno));
    return;
  }
  ssize_t n = ::write(fd, val.data(), val.size());
  if (n < 0) {
    __android_log_print(ANDROID_LOG_ERROR, "OplusGameopt", "write(%s, %s) failed: %s",
                        path, val.c_str(), std::strerror(errno));
  }
  ::close(fd);
}

void writeInt(const char* path, int32_t v) {
  writeNode(path, std::to_string(v));
}

int32_t extractIntField(const std::string& s, const char* key) {
  std::string k(key);
  for (size_t pos = 0; (pos = s.find(k, pos)) != std::string::npos; pos += k.size()) {
    size_t p = pos + k.size();
    if (p < s.size() && (s[p] == '"' || s[p] == '\'')) ++p;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == ':' || s[p] == '=')) ++p;
    if (p < s.size() && (std::isdigit(static_cast<unsigned char>(s[p])) || s[p] == '-')) {
      char* end = nullptr;
      long v = std::strtol(s.c_str() + p, &end, 10);
      if (end != s.c_str() + p) return static_cast<int32_t>(v);
    }
  }
  return -1;
}

int32_t extractLeadingInt(const std::string& s) {
  size_t p = 0;
  while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) ++p;
  if (p >= s.size() || !std::isdigit(static_cast<unsigned char>(s[p]))) return -1;
  char* end = nullptr;
  long v = std::strtol(s.c_str() + p, &end, 10);
  return (end != s.c_str() + p) ? static_cast<int32_t>(v) : -1;
}

int32_t findPidByPkg(const std::string& data) {
  // Extract a likely package token (e.g. com.foo.bar) from plain or JSON string.
  std::string pkg;
  for (size_t i = 0; i < data.size(); ++i) {
    if (std::isalnum(static_cast<unsigned char>(data[i])) || data[i] == '.' || data[i] == '_') {
      size_t j = i;
      bool has_dot = false;
      while (j < data.size() &&
             (std::isalnum(static_cast<unsigned char>(data[j])) || data[j] == '.' ||
              data[j] == '_' || data[j] == ':')) {
        if (data[j] == '.') has_dot = true;
        ++j;
      }
      if (has_dot && j - i >= 5) {
        pkg = data.substr(i, j - i);
        break;
      }
      i = j;
    }
  }
  if (pkg.empty()) return -1;

  DIR* dir = ::opendir("/proc");
  if (!dir) return -1;
  int32_t found = -1;
  struct dirent* ent = nullptr;
  while ((ent = ::readdir(dir)) != nullptr) {
    if (!std::isdigit(static_cast<unsigned char>(ent->d_name[0]))) continue;
    std::string cmd_path = std::string("/proc/") + ent->d_name + "/cmdline";
    int fd = ::open(cmd_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    char buf[256];
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n > 0) {
      buf[n] = '\0';
      if (pkg == buf) {
        found = static_cast<int32_t>(std::strtol(ent->d_name, nullptr, 10));
        break;
      }
    }
  }
  ::closedir(dir);
  return found;
}

void applyKeyThreads(const std::string& s) {
  int32_t rpid = extractIntField(s, "renderPid");
  if (rpid <= 0) rpid = extractIntField(s, "render_pid");
  if (rpid <= 0) rpid = extractIntField(s, "renderThread");
  if (rpid <= 0) rpid = extractIntField(s, "glThread");
  if (rpid <= 0) rpid = extractIntField(s, "tid");
  if (rpid <= 0) rpid = extractLeadingInt(s);
  if (rpid > 0) writeInt(kNodeRenderPid, rpid);

  int32_t upid = extractIntField(s, "uiThread");
  if (upid <= 0) upid = extractIntField(s, "ui_assist");
  if (upid <= 0) upid = extractIntField(s, "uiTid");
  if (upid <= 0) upid = extractIntField(s, "mainThread");
  if (upid > 0) writeInt(kNodeUiAssistThread, upid);
}

bool containsIgnoreCase(const std::string& haystack, const char* needle) {
  std::string h(haystack);
  std::string n(needle);
  std::transform(h.begin(), h.end(), h.begin(), ::toupper);
  std::transform(n.begin(), n.end(), n.begin(), ::toupper);
  return h.find(n) != std::string::npos;
}

}  // namespace

class GameOptService final : public BnGameOptHalService {
 public:
  ::ndk::ScopedAStatus notifyGameInfo(int32_t type, const std::string& data) override {
    switch (type) {
      case 100:  // MSG_PACKAGE_SWITCH
      case 102:  // MSG_NOTIFY_TOP_APP
      case 400:  // MSG_FOREGROUND
      case 402:  // MSG_NEW_GAME_FOREGROUND
      {
        int32_t pid = extractIntField(data, "gamePid");
        if (pid <= 0) pid = extractIntField(data, "game_pid");
        if (pid <= 0) pid = extractIntField(data, "pid");
        if (pid <= 0) pid = findPidByPkg(data);
        if (pid > 0) {
          writeInt(kNodeGamePid, pid);
          writeInt(kNodeHtbEnable, 1);
        }
        int32_t fps = extractIntField(data, "targetFps");
        if (fps <= 0) fps = extractIntField(data, "fps");
        if (fps >= 20 && fps <= 165) writeInt(kNodeTargetFps, fps);
        break;
      }
      case 401:  // MSG_BACKGROUND
      case 404:  // MSG_PIP_CLOSE
        writeInt(kNodeGamePid, 0);
        writeInt(kNodeRenderPid, 0);
        writeInt(kNodeUiAssistThread, 0);
        writeInt(kNodeHtbEnable, 0);
        break;
      case 10:   // MSG_NEW_TARGET_FPS
      case 123:  // MSG_NOTIFY_REFRESH_RATE
      case 134:  // MSG_NOTIFY_HIGH_RES_FPS
      {
        int32_t fps = extractIntField(data, "targetFps");
        if (fps <= 0) fps = extractIntField(data, "fps");
        if (fps <= 0) fps = extractLeadingInt(data);
        if (fps >= 20 && fps <= 165) writeInt(kNodeTargetFps, fps);
        break;
      }
      case 103:  // MSG_GAME_MODE
      case 108:  // MSG_NOTIFY_GT_MODE
        if (containsIgnoreCase(data, "HIGHPERF") || containsIgnoreCase(data, "GT") ||
            data == "1" || data == "2") {
          writeInt(kNodeHtbStrategy, 1);
        } else if (containsIgnoreCase(data, "BALANCE") ||
                   containsIgnoreCase(data, "POWERSAVE") || data == "0") {
          writeInt(kNodeHtbStrategy, 0);
        }
        break;
      case 109:  // MSG_NOTIFY_GL_THREAD
        applyKeyThreads(data);
        break;
      default:
        break;
    }
    return ::ndk::ScopedAStatus::ok();
  }

  ::ndk::ScopedAStatus notifySFBufferProduced(int32_t, int64_t) override {
    return ::ndk::ScopedAStatus::ok();
  }

  ::ndk::ScopedAStatus notifyTGPAfps(int32_t targetFps, int32_t* out) override {
    if (targetFps >= 20 && targetFps <= 165) {
      writeInt(kNodeTargetFps, targetFps);
    }
    if (out) *out = 0;
    return ::ndk::ScopedAStatus::ok();
  }

  ::ndk::ScopedAStatus setCallback(const std::shared_ptr<IGameCallback>& cb,
                                   int32_t* out) override {
    std::lock_guard<std::mutex> lock(cb_mu_);
    if (cb && std::find(callbacks_.begin(), callbacks_.end(), cb) == callbacks_.end()) {
      callbacks_.push_back(cb);
    }
    if (out) *out = 0;
    return ::ndk::ScopedAStatus::ok();
  }

  ::ndk::ScopedAStatus setKeyThread(const std::string& keyThread) override {
    applyKeyThreads(keyThread);
    return ::ndk::ScopedAStatus::ok();
  }

  ::ndk::ScopedAStatus unsetCallback(const std::shared_ptr<IGameCallback>& cb,
                                     int32_t* out) override {
    std::lock_guard<std::mutex> lock(cb_mu_);
    callbacks_.erase(std::remove(callbacks_.begin(), callbacks_.end(), cb), callbacks_.end());
    if (out) *out = 0;
    return ::ndk::ScopedAStatus::ok();
  }

 private:
  std::mutex cb_mu_;
  std::vector<std::shared_ptr<IGameCallback>> callbacks_;
};

int main() {
  ABinderProcess_setThreadPoolMaxThreadCount(4);
  auto service = ::ndk::SharedRefBase::make<GameOptService>();
  const char* kInstance =
      "vendor.oplus.hardware.gameopt.IGameOptHalService/default";
  if (AServiceManager_addService(service->asBinder().get(), kInstance) != 0)
    return 1;
  ABinderProcess_joinThreadPool();
  return 1;
}
