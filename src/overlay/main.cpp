#include <QApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QFont>
#include <QFontMetrics>
#include <QFrame>
#include <QLabel>
#include <QTimer>
#include <QVBoxLayout>
#include <QWindow>
#include <LayerShellQt/Window>

#include <memory>
#include <string>
#include <algorithm>

#include "common/dbus/dbus_interface.h"

namespace {

constexpr int kMinOverlayWidth = 120;
constexpr int kMaxOverlayWidth = 560;
constexpr int kMinOverlayHeight = 30;
constexpr int kHorizontalPadding = 32;
constexpr int kVerticalPadding = 8;

QString serviceName() {
  return QString::fromUtf8(vinput::dbus::kBusName);
}

QString objectPath() {
  return QString::fromUtf8(vinput::dbus::kObjectPath);
}

QString interfaceName() {
  return QString::fromUtf8(vinput::dbus::kInterface);
}

bool CallDaemon(const char* method, const QList<QVariant>& args, QString* result,
                QString* error) {
  auto message =
      QDBusMessage::createMethodCall(serviceName(), objectPath(), interfaceName(), method);
  if (!args.isEmpty()) {
    message.setArguments(args);
  }
  const auto reply = QDBusConnection::sessionBus().call(message, QDBus::Block, 1000);
  if (reply.type() == QDBusMessage::ErrorMessage) {
    if (error != nullptr) {
      *error = reply.errorMessage();
    }
    return false;
  }
  if (result != nullptr) {
    *result = reply.arguments().isEmpty() ? QString{} : reply.arguments().constFirst().toString();
  }
  return true;
}

bool GetDaemonStatus(QString* status, QString* error) {
  return CallDaemon("GetStatus", {}, status, error);
}

bool StartRecording(QString* session_ms, QString* error) {
  return CallDaemon("StartRecording", {}, session_ms, error);
}

bool StopRecording(QString* error) {
  return CallDaemon("StopRecording", {QString{}}, nullptr, error);
}

class VinputOverlay final : public QWidget {
  Q_OBJECT

public:
  explicit VinputOverlay(QWidget* parent = nullptr) : QWidget(parent) {
    setWindowFlags(Qt::FramelessWindowHint | Qt::Tool | Qt::WindowDoesNotAcceptFocus |
                   Qt::WindowStaysOnTopHint);
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_StyledBackground, true);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setFocusPolicy(Qt::NoFocus);

    auto* panel = new QFrame(this);
    panel->setObjectName(QStringLiteral("overlayPanel"));
    panel->setFrameShape(QFrame::NoFrame);
    label_ = new QLabel(panel);
    label_->setAlignment(Qt::AlignCenter);
    label_->setFocusPolicy(Qt::NoFocus);
    label_->setWordWrap(true);
    QFont font = label_->font();
    font.setPointSizeF(11.0);
    label_->setFont(font);
    auto* panelLayout = new QVBoxLayout(panel);
    panelLayout->setContentsMargins(16, 4, 16, 4);
    panelLayout->addWidget(label_);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(panel);
    setStyleSheet(QStringLiteral(
        "#overlayPanel { background-color: rgb(11, 22, 38); border-radius: 14px; }"
        "QLabel { color: white; }"));
    SetMessage(QStringLiteral("正在录音"));
  }

  bool ConnectToDaemon() {
    auto connection = QDBusConnection::sessionBus();
    const bool status_ok = connection.connect(
        serviceName(), objectPath(), interfaceName(), QStringLiteral("StatusChanged"),
        QStringLiteral("s"), this, SLOT(onStatusChanged(QString)));
    const bool delivery_ok = connection.connect(
        serviceName(), objectPath(), interfaceName(), QStringLiteral("DeliveryResult"),
        QStringLiteral("s"), this, SLOT(onDeliveryResult(QString)));
    const bool reset_ok = connection.connect(
        serviceName(), objectPath(), interfaceName(), QStringLiteral("OverlayReset"),
        QStringLiteral("s"), this, SLOT(onOverlayReset(QString)));
    const bool result_ok = connection.connect(
        serviceName(), objectPath(), interfaceName(), QStringLiteral("OverlayResult"),
        QStringLiteral("ss"), this, SLOT(onOverlayResult(QString, QString)));
    return status_ok && delivery_ok && reset_ok && result_ok;
  }

  void SetOwnSessionMs(qulonglong session_ms) { own_session_ms_ = session_ms; }

  void ShowStartFailure(const QString& error) {
    terminal_handled_ = true;
    SetMessage(error.isEmpty() ? QStringLiteral("无法开始录音") : error);
    QTimer::singleShot(2000, this, [] { QCoreApplication::quit(); });
  }

  void ShowOverlay() {
    // Create the platform window before attaching layer-shell properties.
    winId();
    if (auto* handle = windowHandle()) {
      if (auto* layer = LayerShellQt::Window::get(handle)) {
        layer_ = layer;
        layer->setAnchors(LayerShellQt::Window::AnchorBottom);
        layer->setLayer(LayerShellQt::Window::LayerOverlay);
        layer->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityNone);
        layer->setActivateOnShow(false);
        layer->setExclusiveZone(0);
        layer->setMargins(QMargins(0, 0, 0, 6));
        layer->setDesiredSize(size());
        layer->setWantsToBeOnActiveScreen(true);
      }
    }
    show();
  }

private slots:
  void onStatusChanged(QString status) {
    if (terminal_handled_) {
      return;
    }
    if (status == QString::fromUtf8(vinput::dbus::kStatusStarting) ||
        status == QString::fromUtf8(vinput::dbus::kStatusRecording)) {
      SetMessage(QStringLiteral("正在录音"));
    } else if (status == QString::fromUtf8(vinput::dbus::kStatusStopping) ||
               status == QString::fromUtf8(vinput::dbus::kStatusInferring) ||
               status == QString::fromUtf8(vinput::dbus::kStatusPostprocessing)) {
      SetMessage(QStringLiteral("正在识别"));
    } else if (status == QString::fromUtf8(vinput::dbus::kStatusError)) {
      terminal_handled_ = true;
      SetMessage(QStringLiteral("语音输入出错"));
      QTimer::singleShot(2000, this, [] { QCoreApplication::quit(); });
    } else if (status == QString::fromUtf8(vinput::dbus::kStatusIdle)) {
      // DeliveryResult is emitted separately after the final result. Wait for
      // it briefly, but do not keep a broken/ended session on screen forever.
      QTimer::singleShot(5000, this, [this] {
        if (!terminal_handled_) {
          QCoreApplication::quit();
        }
      });
    }
  }

  void onDeliveryResult(QString result) {
    if (terminal_handled_) {
      return;
    }
    terminal_handled_ = true;
    if (result == QString::fromUtf8(vinput::dbus::kDeliveryResultInserted)) {
      QCoreApplication::quit();
      return;
    }
    if (result == QString::fromUtf8(vinput::dbus::kDeliveryResultClipboardSaved)) {
      SetMessage(QStringLiteral("已复制"));
    } else if (result ==
               QString::fromUtf8(vinput::dbus::kDeliveryResultClipboardFailed)) {
      SetMessage(QStringLiteral("复制失败"));
    } else {
      SetMessage(QStringLiteral("未能将文本插入当前输入框"));
    }
    QTimer::singleShot(2000, this, [] { QCoreApplication::quit(); });
  }

  void onOverlayReset(QString timestamp) {
    if (own_session_ms_ == 0) {
      return;
    }
    bool ok = false;
    const qulonglong signal_ms = timestamp.toULongLong(&ok);
    if (ok && signal_ms > own_session_ms_) {
      QCoreApplication::quit();
    }
  }

  void onOverlayResult(QString kind, QString text) {
    if (terminal_handled_) {
      return;
    }
    terminal_handled_ = true;
    if (kind == QString::fromUtf8(vinput::dbus::kOverlayResultNoContent)) {
      QCoreApplication::quit();
      return;
    }
    SetMessage(text.isEmpty() ? QStringLiteral("语音输入出错") : text);
    QTimer::singleShot(2000, this, [] { QCoreApplication::quit(); });
  }

private:
  void SetMessage(const QString& text) {
    if (label_ == nullptr) {
      return;
    }
    label_->setText(text);
    UpdateOverlaySize();
  }

  void UpdateOverlaySize() {
    if (label_ == nullptr) {
      return;
    }
    const QFontMetrics metrics(label_->font());
    const QString text = label_->text();
    const int measured_width = metrics.horizontalAdvance(text);
    const int width = std::clamp(measured_width + kHorizontalPadding + 8,
                                 kMinOverlayWidth, kMaxOverlayWidth);
    const int available_text_width = width - kHorizontalPadding;
    const QRect bounds = metrics.boundingRect(
        QRect(0, 0, available_text_width, 10000), Qt::TextWordWrap, text);
    const int height = std::max(kMinOverlayHeight, bounds.height() + kVerticalPadding);

    setFixedSize(width, height);
    if (layer_ != nullptr) {
      layer_->setDesiredSize(size());
    }
  }

  QLabel* label_ = nullptr;
  LayerShellQt::Window* layer_ = nullptr;
  qulonglong own_session_ms_ = 0;
  bool terminal_handled_ = false;
};

} // namespace

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  app.setApplicationName(QStringLiteral("vinput-ui"));
  app.setApplicationDisplayName(QStringLiteral("Vinput"));
  app.setDesktopFileName(QStringLiteral("vinput"));

  QString status;
  QString error;
  if (!GetDaemonStatus(&status, &error)) {
    qWarning().noquote() << "vinput-ui: failed to contact daemon:" << error;
    return 1;
  }

  const QString idle = QString::fromUtf8(vinput::dbus::kStatusIdle);
  const QString starting = QString::fromUtf8(vinput::dbus::kStatusStarting);
  const QString recording = QString::fromUtf8(vinput::dbus::kStatusRecording);
  const QString stopping = QString::fromUtf8(vinput::dbus::kStatusStopping);
  const QString inferring = QString::fromUtf8(vinput::dbus::kStatusInferring);
  const QString postprocessing = QString::fromUtf8(vinput::dbus::kStatusPostprocessing);

  if (status == starting || status == recording) {
    if (!StopRecording(&error)) {
      qWarning().noquote() << "vinput-ui: failed to stop recording:" << error;
      return 1;
    }
    return 0;
  }
  if (status == stopping || status == inferring || status == postprocessing) {
    qWarning().noquote() << "vinput-ui: daemon is busy (" << status << ")";
    return 0;
  }
  if (status != idle) {
    qWarning().noquote() << "vinput-ui: unexpected daemon status:" << status;
    return 1;
  }

  auto overlay = std::make_unique<VinputOverlay>();
  if (!overlay->ConnectToDaemon()) {
    qWarning() << "vinput-ui: failed to subscribe to daemon signals";
    return 1;
  }
  QString session_ms;
  if (!StartRecording(&session_ms, &error)) {
    qWarning().noquote() << "vinput-ui: failed to start recording:" << error;
    overlay->ShowStartFailure(QStringLiteral("无法开始录音"));
    overlay->ShowOverlay();
    return app.exec();
  }
  overlay->SetOwnSessionMs(session_ms.toULongLong());
  if (session_ms.isEmpty()) {
    qWarning() << "vinput-ui: daemon did not return a session timestamp";
  }

  overlay->ShowOverlay();
  return app.exec();
}

#include "main.moc"
