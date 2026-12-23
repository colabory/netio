#include "netio/plugin/plugin_registry.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "netio/obs/metric_names.h"
#include "netio/obs/metrics.h"
#include "netio/protocol/codec.h"
#include "netio/protocol/protocol_registry.h"

#if defined(NETIO_ENABLE_DYN_PLUGIN) && NETIO_ENABLE_DYN_PLUGIN
#include <dlfcn.h>
#endif

namespace netio {

namespace {

// C ABI codec vtable → C++ Codec/Decoder/Encoder 适配器。
class CAbiDecoder final : public Decoder {
 public:
  explicit CAbiDecoder(const netio_codec_v1* vtable) : vtable_(vtable) {
    state_ = vtable_->new_state != nullptr ? vtable_->new_state() : nullptr;
  }
  ~CAbiDecoder() override {
    if (vtable_->free_state != nullptr) {
      vtable_->free_state(state_);
    }
  }

  Result Feed(BufferView input) override {
    char* payload = nullptr;
    std::size_t len = 0;
    const int rc = vtable_->decode(state_, input.data(), input.size(), &payload, &len);
    if (rc == 1) {
      Result r;
      r.status = Status::kFrame;
      std::string data(payload != nullptr ? std::string(payload, len) : std::string());
      std::free(payload);
      r.message = std::make_unique<ByteMessage>(std::move(data));
      return r;
    }
    if (payload != nullptr) {
      std::free(payload);
    }
    if (rc == 0) {
      return Result{};
    }
    Result r;
    r.status = Status::kError;
    r.error = Error{ErrorCode::kDecodeError, 0, "C ABI plugin decoder error"};
    return r;
  }

  void Reset() override {}
  std::size_t buffered_bytes() const noexcept override { return 0; }

 private:
  const netio_codec_v1* vtable_;
  void* state_ = nullptr;
};

class CAbiEncoder final : public Encoder {
 public:
  explicit CAbiEncoder(const netio_codec_v1* vtable) : vtable_(vtable) {
    state_ = vtable_->new_state != nullptr ? vtable_->new_state() : nullptr;
  }
  ~CAbiEncoder() override {
    if (vtable_->free_state != nullptr) {
      vtable_->free_state(state_);
    }
  }

  Error Encode(const Message& msg, std::string* out) override {
    if (out == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "C ABI encoder: null out"};
    }
    const auto* byte_msg = dynamic_cast<const ByteMessage*>(&msg);
    if (byte_msg == nullptr) {
      return Error{ErrorCode::kEncodeError, 0, "C ABI encoder: message is not ByteMessage"};
    }
    std::size_t len = 0;
    char* frame = vtable_->encode(state_, byte_msg->payload.data(), byte_msg->payload.size(), &len);
    if (frame == nullptr) {
      return Error{ErrorCode::kEncodeError, 0, "C ABI plugin encode failed"};
    }
    out->append(frame, len);
    std::free(frame);
    return Error{};
  }

 private:
  const netio_codec_v1* vtable_;
  void* state_ = nullptr;
};

class CAbiCodec final : public Codec {
 public:
  explicit CAbiCodec(const netio_codec_v1* vtable)
      : vtable_(vtable), name_(vtable->name != nullptr ? vtable->name : "") {}

  std::string_view name() const noexcept override { return name_; }
  std::unique_ptr<Decoder> NewDecoder() const override {
    return std::make_unique<CAbiDecoder>(vtable_);
  }
  std::unique_ptr<Encoder> NewEncoder() const override {
    return std::make_unique<CAbiEncoder>(vtable_);
  }

 private:
  const netio_codec_v1* vtable_;
  std::string name_;
};

}  // namespace

// ---------------------------------------------------------------------------
// host_api 实现
// ---------------------------------------------------------------------------

void PluginRegistry::HostLog(int level, const char* msg, std::size_t len) {
  Instance().Log(level, std::string(msg != nullptr ? msg : "", len));
}

netio_error_t PluginRegistry::HostRegisterCodec(const netio_codec_v1* codec) {
  return Instance().DoRegisterCodec(codec);
}

netio_error_t PluginRegistry::HostRegisterExporter(
    const char* name, std::size_t (*snapshot)(char*, std::size_t, void*), void* user_ctx) {
  if (name == nullptr || name[0] == '\0' || snapshot == nullptr) {
    return NETIO_ERR_INVALID_ARGUMENT;
  }
  PluginRegistry& self = Instance();
  std::lock_guard<std::mutex> lock(self.mu_);
  self.exporters_.push_back(Exporter{name, snapshot, user_ctx});
  return NETIO_OK;
}

netio_error_t PluginRegistry::HostRegisterLogSink(void (*on_log)(int, const char*, std::size_t,
                                                                 void*),
                                                  void* user_ctx) {
  if (on_log == nullptr) {
    return NETIO_ERR_INVALID_ARGUMENT;
  }
  PluginRegistry& self = Instance();
  std::lock_guard<std::mutex> lock(self.mu_);
  self.sinks_.push_back(LogSink{on_log, user_ctx});
  return NETIO_OK;
}

std::uint64_t PluginRegistry::HostNowNs() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}

netio_error_t PluginRegistry::DoRegisterCodec(const netio_codec_v1* codec) {
  if (codec == nullptr || codec->name == nullptr || codec->name[0] == '\0' ||
      codec->decode == nullptr || codec->encode == nullptr) {
    return NETIO_ERR_INVALID_ARGUMENT;
  }
  if (codec->struct_size < sizeof(netio_codec_v1)) {
    return NETIO_ERR_ABI_MISMATCH;
  }
  std::lock_guard<std::mutex> lock(mu_);
  codec_name_storage_.emplace_back(codec->name);
  auto copy = std::make_unique<netio_codec_v1>(*codec);
  copy->name = codec_name_storage_.back().c_str();
  const netio_codec_v1* const vtable = copy.get();
  codec_vtables_.push_back(std::move(copy));

  const std::string codec_name(codec->name);
  auto r = ProtocolRegistry::Instance().Register(codec_name,
                                                 [vtable](const void*) -> std::unique_ptr<Codec> {
                                                   return std::make_unique<CAbiCodec>(vtable);
                                                 });
  if (!r.ok()) {
    return r.error().code == ErrorCode::kInvalidState ? NETIO_ERR_INVALID_STATE : NETIO_ERR_PLUGIN;
  }
  if (loading_) {
    loading_codecs_.push_back(codec_name);
  }
  return NETIO_OK;
}

// ---------------------------------------------------------------------------
// PluginRegistry
// ---------------------------------------------------------------------------

PluginRegistry& PluginRegistry::Instance() {
  static PluginRegistry instance;
  return instance;
}

PluginRegistry::PluginRegistry() {
  host_api_.struct_size = sizeof(netio_host_api_v1);
  host_api_.abi_version = NETIO_PLUGIN_ABI_VERSION;
  host_api_.log = &PluginRegistry::HostLog;
  host_api_.register_codec = &PluginRegistry::HostRegisterCodec;
  host_api_.register_exporter = &PluginRegistry::HostRegisterExporter;
  host_api_.register_log_sink = &PluginRegistry::HostRegisterLogSink;
  host_api_.now_ns = &PluginRegistry::HostNowNs;
}

PluginRegistry::~PluginRegistry() {
  UnloadAll();
}

Result<PluginInfo> PluginRegistry::Load(ManifestFn query, InitFn init, ShutdownFn shutdown,
                                        std::string source) {
  if (query == nullptr || init == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "PluginRegistry::Load null symbol"};
  }
  const netio_plugin_manifest_v1 manifest = query();
  if (manifest.name == nullptr || manifest.name[0] == '\0') {
    return Error{ErrorCode::kInvalidArgument, 0, "plugin manifest has no name"};
  }
  if (manifest.abi_version != NETIO_PLUGIN_ABI_VERSION) {
    return Error{ErrorCode::kAbiMismatch, 0, "plugin ABI version mismatch"};
  }
  if (manifest.struct_size < sizeof(netio_plugin_manifest_v1)) {
    return Error{ErrorCode::kAbiMismatch, 0, "plugin manifest too small"};
  }
  if (manifest.requires_host_api_size > sizeof(netio_host_api_v1)) {
    return Error{ErrorCode::kAbiMismatch, 0, "plugin requires newer host API"};
  }

  PluginInfo info;
  info.name = manifest.name;
  info.version = manifest.version != nullptr ? manifest.version : "";
  info.vendor = manifest.vendor != nullptr ? manifest.vendor : "";
  info.capabilities = manifest.capabilities;
  info.source = std::move(source);

  {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& p : loaded_) {
      if (p.info.name == info.name) {
        return Error{ErrorCode::kInvalidState, 0, "duplicate plugin name"};
      }
    }
    loading_ = true;
    loading_codecs_.clear();
  }

  const netio_error_t rc = init(&host_api_, sizeof(host_api_));

  std::vector<std::string> codec_names;
  {
    std::lock_guard<std::mutex> lock(mu_);
    loading_ = false;
    codec_names.swap(loading_codecs_);
  }

  if (rc != NETIO_OK) {
    for (const auto& name : codec_names) {
      const auto ur = ProtocolRegistry::Instance().Unregister(name);
      (void)ur;
    }
    return Error{ErrorCode::kPluginError, static_cast<int>(rc), "plugin init failed"};
  }

  std::size_t loaded_count = 0;
  {
    std::lock_guard<std::mutex> lock(mu_);
    LoadedPlugin lp;
    lp.info = info;
    lp.shutdown = shutdown;
    lp.registered_codecs = std::move(codec_names);
    loaded_.push_back(std::move(lp));
    loaded_count = loaded_.size();
  }
  Gauge* const gauge = MetricsRegistry::Instance().RegisterGauge(metrics::kPluginLoaded);
  gauge->Set(static_cast<std::int64_t>(loaded_count));
  return Result<PluginInfo>(info);
}

Result<PluginInfo> PluginRegistry::LoadSharedLibrary(const std::string& path) {
#if defined(NETIO_ENABLE_DYN_PLUGIN) && NETIO_ENABLE_DYN_PLUGIN
  void* const handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    return Error{ErrorCode::kPluginError, 0, "dlopen failed"};
  }
  auto query = reinterpret_cast<ManifestFn>(::dlsym(handle, "netio_plugin_query_manifest"));
  auto init = reinterpret_cast<InitFn>(::dlsym(handle, "netio_plugin_init"));
  auto shutdown = reinterpret_cast<ShutdownFn>(::dlsym(handle, "netio_plugin_shutdown"));
  if (query == nullptr || init == nullptr) {
    ::dlclose(handle);
    return Error{ErrorCode::kPluginError, 0, "plugin missing required symbols"};
  }
  Result<PluginInfo> result = Load(query, init, shutdown, path);
  if (!result.ok()) {
    ::dlclose(handle);
    return result;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    loaded_.back().dl_handle = handle;
  }
  return result;
#else
  (void)path;
  return Error{ErrorCode::kUnsupported, 0, "dynamic plugin support disabled at build time"};
#endif
}

void PluginRegistry::UnloadAll() {
  std::vector<LoadedPlugin> plugins;
  {
    std::lock_guard<std::mutex> lock(mu_);
    plugins.swap(loaded_);
    exporters_.clear();
    sinks_.clear();
  }
  std::size_t codecs_removed = 0;
  for (auto it = plugins.rbegin(); it != plugins.rend(); ++it) {
    if (it->shutdown != nullptr) {
      it->shutdown();
    }
    for (const auto& name : it->registered_codecs) {
      const auto r = ProtocolRegistry::Instance().Unregister(name);
      (void)r;
      ++codecs_removed;
    }
#if defined(NETIO_ENABLE_DYN_PLUGIN) && NETIO_ENABLE_DYN_PLUGIN
    if (it->dl_handle != nullptr) {
      ::dlclose(it->dl_handle);
    }
#endif
  }
  (void)codecs_removed;
  if (!plugins.empty()) {
    Gauge* const gauge = MetricsRegistry::Instance().RegisterGauge(metrics::kPluginLoaded);
    gauge->Set(0);
  }
}

std::vector<PluginInfo> PluginRegistry::plugins() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<PluginInfo> out;
  out.reserve(loaded_.size());
  for (const auto& p : loaded_) {
    out.push_back(p.info);
  }
  return out;
}

std::size_t PluginRegistry::size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return loaded_.size();
}

void PluginRegistry::Log(int level, const std::string& message) {
  std::vector<LogSink> sinks;
  {
    std::lock_guard<std::mutex> lock(mu_);
    sinks = sinks_;
  }
  if (!sinks.empty()) {
    for (const auto& sink : sinks) {
      if (sink.on_log != nullptr) {
        sink.on_log(level, message.data(), message.size(), sink.user_ctx);
      }
    }
    return;
  }
  static const char* const kLevelNames[] = {"debug", "info", "warn", "error"};
  const char* const name = (level >= 0 && level <= 3) ? kLevelNames[level] : "log";
  std::fprintf(stderr, "[plugin][%s] %.*s\n", name, static_cast<int>(message.size()),
               message.data());
}

std::string PluginRegistry::CollectExports() {
  std::vector<Exporter> exporters;
  {
    std::lock_guard<std::mutex> lock(mu_);
    exporters = exporters_;
  }
  std::string out;
  for (const auto& exp : exporters) {
    if (exp.snapshot == nullptr) {
      continue;
    }
    std::vector<char> buffer(8192);
    for (int attempt = 0; attempt < 4; ++attempt) {
      const std::size_t need = exp.snapshot(buffer.data(), buffer.size(), exp.user_ctx);
      if (need <= buffer.size()) {
        out.append(buffer.data(), need);
        break;
      }
      buffer.resize(need + 1);
    }
  }
  return out;
}

}  // namespace netio
