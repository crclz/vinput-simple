#include "dbus_service.h"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <sys/eventfd.h>
#include <systemd/sd-bus-vtable.h>
#include <systemd/sd-bus.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "common/dbus/dbus_interface.h"
#include "common/i18n.h"
#include "common/notify/notification_bridge.h"
#include "common/utils/debug_log.h"
#include "common/utils/process_utils.h"

#include "daemon/notify/desktop_notification_sender.h"

using namespace vinput::dbus;

DbusService::DbusService() = default;

DbusService::~DbusService() {
  if (slot_ != nullptr) {
    sd_bus_slot_unref(slot_);
  }
  if (bus_ != nullptr) {
    sd_bus_flush_close_unref(bus_);
  }
  if (notify_fd_ >= 0) {
    close(notify_fd_);
  }
}

namespace {

std::uint64_t MonotonicMilliseconds() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}

int ReplyWithMethodResult(sd_bus_message* m, sd_bus_error* error,
                          const DbusService::MethodResult& result, const char* reply_signature) {
  if (!result.ok) {
    return sd_bus_error_set(error, kErrorOperationFailed, result.message.c_str());
  }

  if (reply_signature == nullptr || reply_signature[0] == '\0') {
    return sd_bus_reply_method_return(m, "");
  }
  return sd_bus_reply_method_return(m, reply_signature, result.payload.c_str());
}

std::string DeliverTextToFcitx(sd_bus* bus, const std::string& text) {
  if (bus == nullptr || text.empty()) {
    return kDeliveryResultFailed;
  }

  sd_bus_message* call = nullptr;
  int ret = sd_bus_message_new_method_call(bus, &call, kFcitxBusName, kFcitxObjectPath,
                                           kFcitxInterface, kFcitxMethodDeliverText);
  if (ret < 0) {
    VLOG_WARN("failed to create Fcitx delivery call: {}", strerror(-ret));
    return kDeliveryResultFailed;
  }

  ret = sd_bus_message_append(call, "s", text.c_str());
  if (ret < 0) {
    VLOG_WARN("failed to append Fcitx delivery text: {}", strerror(-ret));
    sd_bus_message_unref(call);
    return kDeliveryResultFailed;
  }

  sd_bus_error error = SD_BUS_ERROR_NULL;
  sd_bus_message* reply = nullptr;
  ret = sd_bus_call(bus, call, 1000ULL * 1000ULL, &error, &reply);
  if (ret < 0) {
    VLOG_WARN("Fcitx delivery call failed: {}", error.message != nullptr ? error.message : strerror(-ret));
    sd_bus_error_free(&error);
    sd_bus_message_unref(call);
    return kDeliveryResultFailed;
  }
  sd_bus_error_free(&error);

  const char* value = nullptr;
  std::string result = kDeliveryResultFailed;
  if (sd_bus_message_read(reply, "s", &value) >= 0 && value != nullptr) {
    if (value == std::string(kDeliveryResultInserted) ||
        value == std::string(kDeliveryResultClipboardSaved) ||
        value == std::string(kDeliveryResultFailed)) {
      result = value;
    }
  }
  if (reply != nullptr) {
    sd_bus_message_unref(reply);
  }
  sd_bus_message_unref(call);
  return result;
}

bool WriteClipboardViaKlipper(sd_bus* bus, const std::string& text) {
  if (bus == nullptr) {
    return false;
  }
  sd_bus_message* call = nullptr;
  int ret = sd_bus_message_new_method_call(
      bus, &call, "org.kde.klipper", "/klipper", "org.kde.klipper.klipper",
      "setClipboardContents");
  if (ret < 0) {
    return false;
  }
  ret = sd_bus_message_append(call, "s", text.c_str());
  if (ret < 0) {
    sd_bus_message_unref(call);
    return false;
  }
  sd_bus_error error = SD_BUS_ERROR_NULL;
  sd_bus_message* reply = nullptr;
  ret = sd_bus_call(bus, call, 500ULL * 1000ULL, &error, &reply);
  if (reply != nullptr) {
    sd_bus_message_unref(reply);
  }
  sd_bus_error_free(&error);
  sd_bus_message_unref(call);
  return ret >= 0;
}

bool WriteClipboardViaWlCopy(const std::string& text) {
  vinput::process::CommandSpec spec;
  spec.command = "/usr/bin/wl-copy";
  spec.args = {"--type", "text/plain;charset=utf-8"};
  spec.timeout_ms = 1500;
  const auto bytes = std::as_bytes(std::span<const char>(text.data(), text.size()));
  const auto result = vinput::process::Run(spec, bytes);
  if (result.launch_failed || result.timed_out || result.exit_code != 0) {
    VLOG_WARN("wl-copy failed: launch_failed={} timed_out={} exit_code={}",
              result.launch_failed, result.timed_out, result.exit_code);
    return false;
  }
  return true;
}

bool WriteSystemClipboard(sd_bus* bus, const std::string& text) {
  if (text.empty()) {
    return false;
  }
  if (WriteClipboardViaKlipper(bus, text)) {
    return true;
  }
  return WriteClipboardViaWlCopy(text);
}

} // namespace

static const sd_bus_vtable vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD(kMethodStartRecording, "", "s", &DbusService::handleStartRecording,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(kMethodStartCommandRecording, "s", "", &DbusService::handleStartCommandRecording,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(kMethodStopRecording, "s", "s", &DbusService::handleStopRecording,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(kMethodCancelOperation, "b", "", &DbusService::handleCancelOperation,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(kMethodGetStatus, "", "s", &DbusService::handleGetStatus,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(kMethodGetAsrBackendState, "", "sssssbbas",
                  &DbusService::handleGetAsrBackendState, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(kMethodReloadAsrBackend, "", "", &DbusService::handleReloadAsrBackend,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(kMethodStartClient, "s", "", &DbusService::handleStartClient,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(kMethodStopClient, "s", "", &DbusService::handleStopClient,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(kMethodGetClientStatuses, "", "a(sbx)", &DbusService::handleGetClientStatuses,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(kMethodTranscribeStream, "hsb", "s", &DbusService::handleTranscribeStream,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL(kSignalRecognitionResult, "s", 0),
    SD_BUS_SIGNAL(kSignalDeliveryResult, "s", 0),
    SD_BUS_SIGNAL(kSignalOverlayReset, "s", 0),
    SD_BUS_SIGNAL(kSignalOverlayResult, "ss", 0),
    SD_BUS_SIGNAL(kSignalRecognitionPartial, "s", 0),
    SD_BUS_SIGNAL(kSignalStatusChanged, "s", 0),
    SD_BUS_SIGNAL(kSignalStreamEvent, "ss", 0),
    SD_BUS_VTABLE_END,
};

bool DbusService::Start(std::string* error) {
  notify_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (notify_fd_ < 0) {
    if (error != nullptr) {
      *error = std::string("failed to create eventfd: ") + strerror(errno);
    }
    return false;
  }

  int ret = sd_bus_open_user(&bus_);
  if (ret < 0) {
    if (error != nullptr) {
      *error = std::string("failed to open user bus: ") + strerror(-ret);
    }
    return false;
  }

  ret = sd_bus_add_object_vtable(bus_, &slot_, kObjectPath, kInterface, vtable, this);
  if (ret < 0) {
    if (error != nullptr) {
      *error = std::string("failed to add D-Bus vtable: ") + strerror(-ret);
    }
    return false;
  }

  ret = sd_bus_request_name(bus_, kBusName,
                            SD_BUS_NAME_REPLACE_EXISTING | SD_BUS_NAME_ALLOW_REPLACEMENT);
  if (ret < 0) {
    if (error != nullptr) {
      *error = std::string("failed to request D-Bus name: ") + strerror(-ret);
    }
    return false;
  }

  // Deliver any notifications/signals queued during early daemon initialization
  // before notify_fd_ and bus_ existed.
  FlushEmitQueue();
  VLOG_INFO("DBus service started on {}", kBusName);
  return true;
}

int DbusService::GetFd() const {
  return sd_bus_get_fd(bus_);
}

int DbusService::GetNotifyFd() const {
  return notify_fd_;
}

bool DbusService::ProcessOnce() {
  const int ret = sd_bus_process(bus_, nullptr);
  if (ret < 0) {
    VLOG_ERROR("sd_bus_process failed: {}", strerror(-ret));
    return false;
  }
  return ret > 0;
}

void DbusService::FlushEmitQueue() {
  // Drain the eventfd counter
  uint64_t val = 0;
  (void)read(notify_fd_, &val, sizeof(val));

  std::vector<PendingEmit> local;
  {
    const std::scoped_lock lock(emit_mutex_);
    local.swap(emit_queue_);
  }

  for (const auto& item : local) {
    // No default: -Wswitch makes a new PendingEmit::Type a build error.
    switch (item.type) {
    case PendingEmit::Type::Result:
      sd_bus_emit_signal(bus_, kObjectPath, kInterface, kSignalRecognitionResult, "s",
                         item.payload.c_str());
      break;
    case PendingEmit::Type::ResultForFcitx: {
      sd_bus_emit_signal(bus_, kObjectPath, kInterface, kSignalRecognitionResult, "s",
                         item.payload.c_str());

      std::string delivery = DeliverTextToFcitx(bus_, item.delivery_text);
      if (delivery == kDeliveryResultClipboardSaved &&
          !WriteSystemClipboard(bus_, item.delivery_text)) {
        delivery = kDeliveryResultClipboardFailed;
      }
      sd_bus_emit_signal(bus_, kObjectPath, kInterface, kSignalDeliveryResult, "s",
                         delivery.c_str());
      break;
    }
    case PendingEmit::Type::OverlayResult:
      sd_bus_emit_signal(bus_, kObjectPath, kInterface, kSignalOverlayResult, "ss",
                         item.overlay_kind.c_str(), item.payload.c_str());
      break;
    case PendingEmit::Type::Partial:
      sd_bus_emit_signal(bus_, kObjectPath, kInterface, kSignalRecognitionPartial, "s",
                         item.payload.c_str());
      break;
    case PendingEmit::Type::Status:
      sd_bus_emit_signal(bus_, kObjectPath, kInterface, kSignalStatusChanged, "s",
                         item.payload.c_str());
      break;
    case PendingEmit::Type::DesktopNotification:
      if (!vinput::daemon::notify::SendDesktopNotification(bus_, item.desktop_notification)) {
        VLOG_WARN("failed to send desktop notification: title='{}'",
                  item.desktop_notification.title);
      }
      break;
    case PendingEmit::Type::StreamEvent:
      sd_bus_emit_signal(bus_, kObjectPath, kInterface, kSignalStreamEvent, "ss",
                         item.client_id.c_str(), item.payload.c_str());
      break;
    }
  }

  if (bus_ != nullptr) {
    (void)sd_bus_flush(bus_);
  }
}

void DbusService::EnqueueEmit(PendingEmit item) {
  {
    const std::scoped_lock lock(emit_mutex_);
    emit_queue_.push_back(std::move(item));
  }
  uint64_t val = 1;
  (void)write(notify_fd_, &val, sizeof(val));
}

void DbusService::EmitRecognitionResult(const std::string& text) {
  PendingEmit item;
  item.type = PendingEmit::Type::Result;
  item.payload = text;
  EnqueueEmit(std::move(item));
}

void DbusService::EmitRecognitionResultForFcitx(const std::string& payload,
                                                const std::string& commit_text) {
  PendingEmit item;
  item.type = PendingEmit::Type::ResultForFcitx;
  item.payload = payload;
  item.delivery_text = commit_text;
  EnqueueEmit(std::move(item));
}

void DbusService::EmitOverlayResult(const std::string& kind, const std::string& text) {
  PendingEmit item;
  item.type = PendingEmit::Type::OverlayResult;
  item.overlay_kind = kind;
  item.payload = text;
  EnqueueEmit(std::move(item));
}

void DbusService::EmitRecognitionPartial(const std::string& text) {
  PendingEmit item;
  item.type = PendingEmit::Type::Partial;
  item.payload = text;
  EnqueueEmit(std::move(item));
}

void DbusService::EmitStatusChanged(const std::string& status) {
  PendingEmit item;
  item.type = PendingEmit::Type::Status;
  item.payload = status;
  EnqueueEmit(std::move(item));
}

void DbusService::EmitDesktopNotification(const vinput::notify::Notification& notification) {
  PendingEmit item;
  item.type = PendingEmit::Type::DesktopNotification;
  item.desktop_notification = notification;
  EnqueueEmit(std::move(item));
}

void DbusService::EmitStreamEvent(const std::string& client_id, const std::string& json_line) {
  PendingEmit item;
  item.type = PendingEmit::Type::StreamEvent;
  item.client_id = client_id;
  item.payload = json_line;
  EnqueueEmit(std::move(item));
}

void DbusService::SetStartHandler(std::function<MethodResult()> handler) {
  start_handler_ = std::move(handler);
}

void DbusService::SetStartCommandHandler(std::function<MethodResult(const std::string&)> handler) {
  start_command_handler_ = std::move(handler);
}

void DbusService::SetStopHandler(std::function<MethodResult(const std::string& scene_id)> handler) {
  stop_handler_ = std::move(handler);
}

void DbusService::SetCancelOperationHandler(
    std::function<MethodResult(bool commit_raw_text)> handler) {
  cancel_operation_handler_ = std::move(handler);
}

void DbusService::SetStatusHandler(std::function<std::string()> handler) {
  status_handler_ = std::move(handler);
}

void DbusService::SetAsrBackendStateHandler(
    std::function<vinput::dbus::AsrBackendState()> handler) {
  asr_backend_state_handler_ = std::move(handler);
}

void DbusService::SetReloadAsrBackendHandler(std::function<MethodResult()> handler) {
  reload_asr_backend_handler_ = std::move(handler);
}

void DbusService::SetStartClientHandler(std::function<MethodResult(const std::string&)> handler) {
  start_client_handler_ = std::move(handler);
}

void DbusService::SetStopClientHandler(std::function<MethodResult(const std::string&)> handler) {
  stop_client_handler_ = std::move(handler);
}

void DbusService::SetGetClientStatusesHandler(
    std::function<std::vector<vinput::dbus::ClientStatus>()> handler) {
  get_client_statuses_handler_ = std::move(handler);
}

void DbusService::SetTranscribeStreamHandler(TranscribeStreamHandler handler) {
  transcribe_stream_handler_ = std::move(handler);
}

int DbusService::handleTranscribeStream(sd_bus_message* m, void* userdata, sd_bus_error* error) {
  auto* self = static_cast<DbusService*>(userdata);
  int raw_fd = -1;
  const char* scene_id = nullptr;
  int ime = 0;
  const int r = sd_bus_message_read(m, "hsb", &raw_fd, &scene_id, &ime);
  if (r < 0 || raw_fd < 0) {
    return sd_bus_error_set(error, kErrorOperationFailed, _("invalid stream arguments"));
  }
  const int dup_fd = fcntl(raw_fd, F_DUPFD_CLOEXEC, 0);
  if (dup_fd < 0) {
    return sd_bus_error_set(error, kErrorOperationFailed,
                            _("failed to duplicate stream file descriptor"));
  }
  if (!self->transcribe_stream_handler_) {
    close(dup_fd);
    return ReplyWithMethodResult(
        m, error, MethodResult::Failure(_("transcribe stream handler not configured")), "");
  }
  const auto result =
      self->transcribe_stream_handler_(dup_fd, (scene_id != nullptr) ? scene_id : "", ime != 0);
  return ReplyWithMethodResult(m, error, result, "s");
}

int DbusService::handleStartRecording(sd_bus_message* m, void* userdata, sd_bus_error* error) {
  auto* self = static_cast<DbusService*>(userdata);
  const bool lane_idle =
      !self->status_handler_ || self->status_handler_() == vinput::dbus::kStatusIdle;
  std::string start_ms;
  if (lane_idle) {
    start_ms = std::to_string(MonotonicMilliseconds());
    (void)sd_bus_emit_signal(self->bus_, kObjectPath, kInterface, kSignalOverlayReset, "s",
                             start_ms.c_str());
  }

  MethodResult result;
  if (self->start_handler_) {
    result = self->start_handler_();
  }
  if (result.ok && lane_idle) {
    result.payload = start_ms;
  }
  return ReplyWithMethodResult(m, error, result, "s");
}

int DbusService::handleStartCommandRecording(sd_bus_message* m, void* userdata,
                                             sd_bus_error* error) {
  auto* self = static_cast<DbusService*>(userdata);
  const char* selected_text = "";
  const int ret = sd_bus_message_read(m, "s", &selected_text);
  if (ret < 0) {
    VLOG_ERROR("failed to read StartCommandRecording text: {}", strerror(-ret));
    return ret;
  }

  MethodResult result;
  if (self->start_command_handler_) {
    result = self->start_command_handler_(selected_text != nullptr ? selected_text : "");
  }
  return ReplyWithMethodResult(m, error, result, "");
}

int DbusService::handleStopRecording(sd_bus_message* m, void* userdata, sd_bus_error* error) {
  auto* self = static_cast<DbusService*>(userdata);
  const char* scene_id = "";
  const int ret = sd_bus_message_read(m, "s", &scene_id);
  if (ret < 0) {
    VLOG_ERROR("failed to read StopRecording scene id: {}", strerror(-ret));
    return ret;
  }

  MethodResult result;
  if (self->stop_handler_) {
    result = self->stop_handler_(scene_id != nullptr ? scene_id : "");
  }
  return ReplyWithMethodResult(m, error, result, "s");
}

int DbusService::handleCancelOperation(sd_bus_message* m, void* userdata, sd_bus_error* error) {
  auto* self = static_cast<DbusService*>(userdata);
  int commit_raw_text = 0;
  const int ret = sd_bus_message_read(m, "b", &commit_raw_text);
  if (ret < 0) {
    VLOG_ERROR("failed to read CancelOperation action: {}", strerror(-ret));
    return ret;
  }

  MethodResult result;
  if (self->cancel_operation_handler_) {
    result = self->cancel_operation_handler_(commit_raw_text != 0);
  }
  return ReplyWithMethodResult(m, error, result, "");
}

int DbusService::handleGetStatus(sd_bus_message* m, void* userdata, sd_bus_error* error) {
  (void)error;
  auto* self = static_cast<DbusService*>(userdata);
  std::string status = kStatusIdle;
  if (self->status_handler_) {
    status = self->status_handler_();
  }
  return sd_bus_reply_method_return(m, "s", status.c_str());
}

int DbusService::handleGetAsrBackendState(sd_bus_message* m, void* userdata, sd_bus_error* error) {
  (void)error;
  auto* self = static_cast<DbusService*>(userdata);
  vinput::dbus::AsrBackendState state;
  if (self->asr_backend_state_handler_) {
    state = self->asr_backend_state_handler_();
  }
  sd_bus_message* reply = nullptr;
  int r = sd_bus_message_new_method_return(m, &reply);
  if (r < 0) {
    return r;
  }
  r = sd_bus_message_append(reply, "sssssbb", state.target_provider_id.c_str(),
                            state.target_model_id.c_str(), state.effective_provider_id.c_str(),
                            state.effective_model_id.c_str(), state.last_error.c_str(),
                            state.reload_in_progress ? 1 : 0, state.has_effective_backend ? 1 : 0);
  if (r < 0) {
    sd_bus_message_unref(reply);
    return r;
  }
  r = sd_bus_message_open_container(reply, 'a', "s");
  if (r < 0) {
    sd_bus_message_unref(reply);
    return r;
  }
  for (const auto& endpoint : state.remote_endpoints) {
    r = sd_bus_message_append_basic(reply, 's', endpoint.c_str());
    if (r < 0) {
      sd_bus_message_unref(reply);
      return r;
    }
  }
  r = sd_bus_message_close_container(reply);
  if (r < 0) {
    sd_bus_message_unref(reply);
    return r;
  }
  r = sd_bus_send(nullptr, reply, nullptr);
  sd_bus_message_unref(reply);
  return r;
}

int DbusService::handleReloadAsrBackend(sd_bus_message* m, void* userdata, sd_bus_error* error) {
  auto* self = static_cast<DbusService*>(userdata);
  MethodResult result;
  if (self->reload_asr_backend_handler_) {
    result = self->reload_asr_backend_handler_();
  }
  return ReplyWithMethodResult(m, error, result, "");
}

int DbusService::handleStartClient(sd_bus_message* m, void* userdata, sd_bus_error* error) {
  auto* self = static_cast<DbusService*>(userdata);
  const char* client_id = "";
  const int ret = sd_bus_message_read(m, "s", &client_id);
  if (ret < 0) {
    VLOG_ERROR("failed to read StartClient id: {}", strerror(-ret));
    return ret;
  }

  MethodResult result;
  if (self->start_client_handler_) {
    result = self->start_client_handler_(client_id != nullptr ? client_id : "");
  }
  return ReplyWithMethodResult(m, error, result, "");
}

int DbusService::handleStopClient(sd_bus_message* m, void* userdata, sd_bus_error* error) {
  auto* self = static_cast<DbusService*>(userdata);
  const char* client_id = "";
  const int ret = sd_bus_message_read(m, "s", &client_id);
  if (ret < 0) {
    VLOG_ERROR("failed to read StopClient id: {}", strerror(-ret));
    return ret;
  }

  MethodResult result;
  if (self->stop_client_handler_) {
    result = self->stop_client_handler_(client_id != nullptr ? client_id : "");
  }
  return ReplyWithMethodResult(m, error, result, "");
}

namespace {

int AppendClientStatusItem(sd_bus_message* reply, const vinput::dbus::ClientStatus& item) {
  int r = sd_bus_message_open_container(reply, 'r', "sbx");
  if (r < 0) {
    return r;
  }
  r = sd_bus_message_append(reply, "sbx", item.id.c_str(), item.running ? 1 : 0,
                            static_cast<int64_t>(item.pid));
  if (r < 0) {
    return r;
  }
  return sd_bus_message_close_container(reply);
}

} // namespace

int DbusService::handleGetClientStatuses(sd_bus_message* m, void* userdata, sd_bus_error* error) {
  (void)error;
  auto* self = static_cast<DbusService*>(userdata);
  std::vector<vinput::dbus::ClientStatus> statuses;
  if (self->get_client_statuses_handler_) {
    statuses = self->get_client_statuses_handler_();
  }

  sd_bus_message* reply = nullptr;
  int r = sd_bus_message_new_method_return(m, &reply);
  if (r < 0) {
    return r;
  }

  r = sd_bus_message_open_container(reply, 'a', "(sbx)");
  if (r < 0) {
    sd_bus_message_unref(reply);
    return r;
  }

  for (const auto& item : statuses) {
    r = AppendClientStatusItem(reply, item);
    if (r < 0) {
      sd_bus_message_unref(reply);
      return r;
    }
  }

  r = sd_bus_message_close_container(reply);
  if (r < 0) {
    sd_bus_message_unref(reply);
    return r;
  }

  r = sd_bus_send(nullptr, reply, nullptr);
  sd_bus_message_unref(reply);
  return r;
}
