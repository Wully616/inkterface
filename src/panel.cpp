#include "panel.hpp"
#include "dashboard.hpp"

#include <QByteArray>
#include <QCoreApplication>
#include <QDataStream>
#include <QDebug>
#include <QObject>
#include <QUuid>

#define SERVICE_UUID                                                                               \
    QUuid { "95c7b479-8e84-4ce7-a121-faf74bf48c84" }
#define TOPLINE_UUID                                                                               \
    QUuid { "d6f4c07e-4a21-4c69-bd15-43a38a871900" }
#define MIDLINE_UUID                                                                               \
    QUuid { "d6f4c07e-4a21-4c69-bd15-43a38a871901" }
#define BOTLINE_UUID                                                                               \
    QUuid { "d6f4c07e-4a21-4c69-bd15-43a38a871902" }
#define KEYVAL_UUID                                                                                \
    QUuid { "d6f4c07e-4a21-4c69-bd15-43a38a871903" }
#define VECTOR_UUID                                                                                \
    QUuid { "d6f4c07e-4a21-4c69-bd15-43a38a871904" }
#define ARTWORK_UUID                                                                               \
    QUuid { "d6f4c07e-4a21-4c69-bd15-43a38a871905" }
#define TILE_UPDATE_CAPABILITY_UUID                                                                \
    QUuid { "d6f4c07e-4a21-4c69-bd15-43a38a871908" }
#define BACKLIGHT_POWER_UUID                                                                      \
    QUuid { "d6f4c07e-4a21-4c69-bd15-43a38a871907" }
#define FLUSH_UUID                                                                                 \
    QUuid { "d6f4c07e-4a21-4c69-bd15-43a38a8719FF" }

#define CONN_INTERVAL 2000

// durations that can trigger connection re-evaluation (in seconds)
#define CONN_WARNING std::chrono::duration<double>(45)
#define CONN_LOST std::chrono::duration<double>(60)

using namespace Qt::Literals::StringLiterals;

Panel::Panel(QObject *parent)
    : QObject(parent)
    , m_finder(new PanelFinder(this))
    , m_state(new PanelState(this))
    , m_dashboard(new Dashboard(m_state, this))
    , m_frameTransport([this](const QByteArray &packet) {
        if (!m_service) {
            return;
        }
        const auto characteristic = m_service->characteristic(ARTWORK_UUID);
        if (characteristic.isValid()) {
            m_service->writeCharacteristic(characteristic, packet);
        }
    })
    , m_connTimer(new QTimer(this))
    , m_sendTimer(new QTimer(this))
    , m_usbFallbackTimer(new QTimer(this))
{
    connect(m_finder, &PanelFinder::panelsChanged, this, &Panel::connCheck);

    m_connTimer->setSingleShot(false);
    m_connTimer->setInterval(CONN_INTERVAL);
    connect(m_connTimer, &QTimer::timeout, this, &Panel::connCheck);
    m_connTimer->start();

    m_sendTimer->setSingleShot(false);
    m_sendTimer->setInterval(EINK_SEND_INTERVAL_MS);
    connect(m_sendTimer, &QTimer::timeout, this, &Panel::sendState);
    m_sendTimer->start();

    m_usbFallbackTimer->setSingleShot(true);
    connect(m_usbFallbackTimer, &QTimer::timeout, this, &Panel::enableBleFrameFallback);
    connect(&m_usbFrameTransport, &UsbFrameTransport::panelConnectionChanged, this,
            &Panel::onUsbPanelConnectionChanged);
    connect(&m_usbFrameTransport, &UsbFrameTransport::linkActivity, this, [this]() {
        m_lastComms = std::chrono::steady_clock::now();
    });
    connect(&m_usbFrameTransport, &UsbFrameTransport::frameFinished, this, [this](bool success) {
        if (!success) {
            // it never made it to the panel, so send it again even if nothing changes
            m_hasSentFrame = false;
        }
    });

    connect(m_state, &PanelState::lcdBacklightOnChanged, this,
            &Panel::sendLcdBacklightState);
    connect(m_dashboard, &Dashboard::idleChanged, this, &Panel::sendLcdBacklightState);
    connect(m_dashboard, &Dashboard::revisionChanged, this, &Panel::sendLcdBacklightState);
}

Panel::~Panel()
{
    m_stopping = true;
    m_frameTransportSupported = false;
    m_usbFallbackTimer->stop();
    m_usbFrameTransport.stop();
    if (m_controller) {
        m_controller->disconnectFromDevice();
    }
}

void Panel::stop()
{
    m_stopping = true;
    m_frameTransportSupported = false;
    m_usbFallbackTimer->stop();
    m_usbFrameTransport.stop();
    if (m_controller) {
        m_controller->disconnectFromDevice();
    }
    QTimer::singleShot(1000, this, [&]() { QCoreApplication::quit(); });
}

void Panel::onControllerStateChanged(QLowEnergyController::ControllerState state)
{
    qDebug() << "New controller state: " << state;
    if (!isConnected()) {
        qDebug() << "lost connection, clearing...";
        clearConnection();
        m_finder->startDiscovery();
        return;
    }
    if (state == QLowEnergyController::ConnectedState) {
        qDebug() << "connected, discovering services...";
        m_connecting = false;
        m_controller->discoverServices();
    }
}

void Panel::onControllerServicesDiscovered()
{
    if (!m_controller || m_controller->state() == QLowEnergyController::UnconnectedState) {
        return;
    }
    auto services = m_controller->services();
    qDebug() << "Discovered " << services.count() << " services!";
    if (m_service) {
        return;
    }
    m_service = m_controller->createServiceObject(SERVICE_UUID, this);
    if (!m_service) {
        qDebug() << "Failed to create service!";
        clearConnection();
        m_finder->startDiscovery();
        return;
    }
    connect(m_service, &QLowEnergyService::stateChanged, this, &Panel::onServiceStateChanged);
    connect(m_service, &QLowEnergyService::errorOccurred, this, &Panel::onServiceError);
    connect(m_service, &QLowEnergyService::characteristicWritten, this,
            &Panel::onServiceCharacteristicWritten);
    m_service->discoverDetails();
    m_lastComms = std::chrono::steady_clock::now();
}

void Panel::onControllerError(QLowEnergyController::Error error)
{
    qDebug() << "controller error:" << error;
    clearConnection();
    m_finder->startDiscovery();
}

void Panel::onServiceStateChanged(QLowEnergyService::ServiceState state)
{
    qDebug() << "New service state: " << state;
    if (state != QLowEnergyService::RemoteServiceDiscovered) {
        return;
    }
    qDebug() << "Found " << m_service->characteristics().count() << "characteristics!";
    m_frameTransportSupported = m_service->characteristic(ARTWORK_UUID).isValid();
    const bool tileUpdatesSupported =
        m_service->characteristic(TILE_UPDATE_CAPABILITY_UUID).isValid();
    m_bleTileUpdatesSupported = tileUpdatesSupported;
    m_frameTransport.setTileUpdatesSupported(tileUpdatesSupported);
    qDebug() << "LCD tile updates supported:" << tileUpdatesSupported;
    const bool lcd5b = m_device.name().startsWith(u"INKTF-5B-"_s);
    m_bleFrameTransportReady = m_frameTransportSupported && !lcd5b;
    m_usingUsbFrames = false;
    m_frameTransport.setReady(m_bleFrameTransportReady);
    if (lcd5b) {
        if (m_frameTransportSupported) {
            m_sendTimer->stop();
        }
        qInfo() << "probing USB frame transport for" << m_device.name()
                << "with BLE fallback";
        m_usbFrameTransport.probePanel(m_device.name());
        if (m_frameTransportSupported) {
            m_usbFallbackTimer->start(2500);
        } else {
            m_sendTimer->start(250);
        }
    } else {
        m_sendTimer->start(250);
    }
    m_lastComms = std::chrono::steady_clock::now();
    m_lastLcdBacklightOnSent = -1;
    sendLcdBacklightState();
}

void Panel::onServiceError(QLowEnergyService::ServiceError error)
{
    qDebug() << "service error:" << error;
    clearConnection();
    m_finder->startDiscovery();
}

void Panel::enableBleFrameFallback()
{
    if (!m_frameTransportSupported || !m_service ||
        m_service->state() != QLowEnergyService::RemoteServiceDiscovered ||
        m_usingUsbFrames || m_bleFrameTransportReady) {
        return;
    }
    qInfo() << "USB frame transport unavailable; using BLE frames";
    m_frameTransport.setTileUpdatesSupported(m_bleTileUpdatesSupported);
    m_frameTransport.setReady(true);
    m_bleFrameTransportReady = true;
    m_lastSentFrame = {};
    m_hasSentFrame = false;
    m_sendTimer->start(250);
    sendState();
}

void Panel::onUsbPanelConnectionChanged(bool connected)
{
    if (m_stopping || !m_device.name().startsWith(u"INKTF-5B-"_s)) {
        return;
    }
    if (connected) {
        m_usbFallbackTimer->stop();
        qInfo() << "using USB for LCD frames; BLE remains active for controls";
        m_usingUsbFrames = true;
        m_bleFrameTransportReady = false;
        m_frameTransport.setReady(false);
    } else if (m_frameTransportSupported && m_service &&
               m_service->state() == QLowEnergyService::RemoteServiceDiscovered) {
        m_usingUsbFrames = false;
        if (!m_bleFrameTransportReady) {
            enableBleFrameFallback();
            return;
        }
    }
    m_lastSentFrame = {};
    m_hasSentFrame = false;
    if (m_service && m_service->state() == QLowEnergyService::RemoteServiceDiscovered) {
        m_sendTimer->setInterval(m_sendInterval);
        m_sendTimer->start(250);
        sendState();
    }
}

void Panel::onServiceCharacteristicWritten(
    const QLowEnergyCharacteristic &characteristic, [[maybe_unused]] const QByteArray &value)
{
    m_lastComms = std::chrono::steady_clock::now();
    if (m_frameTransportSupported && characteristic.uuid() == QBluetoothUuid(ARTWORK_UUID)) {
        m_frameTransport.writeCompleted();
    }
}


void Panel::sendLcdBacklightState()
{
    if (!m_device.name().startsWith(u"INKTF-5B-"_s) || !m_service ||
        m_service->state() != QLowEnergyService::RemoteServiceDiscovered) {
        return;
    }
    const auto characteristic = m_service->characteristic(BACKLIGHT_POWER_UUID);
    if (!characteristic.isValid()) {
        return; // Older LCD-5B firmware has no backlight power command.
    }

    const bool idleOff = m_dashboard->isIdle() && m_dashboard->backlightOffOnIdle();
    const bool enabled = m_state->lcdBacklightOn() && !idleOff;
    if (static_cast<int>(enabled) == m_lastLcdBacklightOnSent) {
        return;
    }
    m_service->writeCharacteristic(characteristic, QByteArray(1, char(enabled ? 1 : 0)));
    m_lastLcdBacklightOnSent = enabled ? 1 : 0;
    qDebug() << "sent LCD-5B backlight" << (enabled ? "on" : "off");
}


void Panel::writeLine(const QUuid &uuid, const QString &value)
{
    if (!m_service || m_service->state() != QLowEnergyService::RemoteServiceDiscovered) {
        return;
    }
    auto c = m_service->characteristic(uuid);
    if (c.isValid()) {
        m_service->writeCharacteristic(c, value.left(42).toStdString().c_str());
    }
}

// Packs text into a zero-padded field of exactly `size` bytes. The last byte is always zero, and
// text that is too long is cut between characters rather than in the middle of one.
static QByteArray packText(const QString &text, qsizetype size)
{
    QByteArray utf8 = text.toUtf8();
    if (utf8.size() >= size) {
        qsizetype end = size - 1;
        while (end > 0 && (static_cast<uchar>(utf8.at(end)) & 0xC0) == 0x80) {
            --end;
        }
        utf8.truncate(end);
    }
    return utf8.leftJustified(size, '\0');
}

void Panel::writeKeyVal(const uint8_t &index, const QString &key, const QString &value)
{
    if (!m_service || m_service->state() != QLowEnergyService::RemoteServiceDiscovered) {
        return;
    }
    auto c = m_service->characteristic(KEYVAL_UUID);
    if (c.isValid()) {
        QByteArray ba;
        QDataStream s(&ba, QDataStream::WriteOnly);
        s.setByteOrder(QDataStream::ByteOrder(QSysInfo::ByteOrder));

        const QByteArray keyField = packText(key, 32);
        const QByteArray valueField = packText(value, 32);
        s << index;
        s.writeRawData(keyField.constData(), keyField.size());
        s.writeRawData(valueField.constData(), valueField.size());
        m_service->writeCharacteristic(c, ba);
    }
}

void Panel::writePoints(const uint8_t &index, const PanelField *field)
{
    if (!m_service || m_service->state() != QLowEnergyService::RemoteServiceDiscovered) {
        return;
    }
    auto c = m_service->characteristic(VECTOR_UUID);
    if (c.isValid()) {
        QByteArray ba;
        QDataStream s(&ba, QDataStream::WriteOnly);
        s.setByteOrder(QDataStream::ByteOrder(QSysInfo::ByteOrder));
        s.setFloatingPointPrecision(QDataStream::SinglePrecision);

        s << index;
        if (qFuzzyCompare(field->xMax() + 1.0, field->xMin() + 1.0) ||
            qFuzzyCompare(field->yMax() + 1.0, field->yMin() + 1.0)) {
            // handle potential divide by zero errors, if line is flat, draw a flat line
            s << uint8_t(4);
            s << float(field->yMin());
            s << float(field->yMax());
            s << uint8_t(0);
            s << uint8_t(255 / 2);
            s << uint8_t(255);
            s << uint8_t(255 / 2);
        } else {
            // usually we just scale the x/y axis to the full range of a uint16
            s << uint8_t(field->points().size() * 2);
            s << float(field->yMin());
            s << float(field->yMax());
            double x, y;
            for (const auto &point : field->points()) {
                // we pack these into uint16_t to ease the unpack on the esp32
                x = 255.0 * ((point.x() - field->xMin()) / (field->xMax() - field->xMin()));
                y = 255.0 * ((point.y() - field->yMin()) / (field->yMax() - field->yMin()));
                s << uint8_t(x);
                s << uint8_t(y);
            }
        }

        m_service->writeCharacteristic(c, ba);
    }
}

void Panel::flushDisplay()
{
    if (!m_service || m_service->state() != QLowEnergyService::RemoteServiceDiscovered) {
        return;
    }
    auto c = m_service->characteristic(FLUSH_UUID);
    if (c.isValid()) {
        m_service->writeCharacteristic(
            c, QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss A").toLatin1());
    }
}

void Panel::connCheck()
{
    if (m_stopping || m_connecting) {
        return;
    }
    auto panel = m_finder->panel();
    bool matches = panel->name() == m_device.name();
    bool found = m_finder->panelFound();
    if (isConnected()) {
        auto delta = std::chrono::steady_clock::now() - m_lastComms;
        if (!matches) {
            qDebug() << "Removing connection, doesn't match.";
            clearConnection();
            m_finder->startDiscovery();
        } else if (delta > CONN_LOST && !m_usbFrameTransport.isConnected()) {
            qWarning() << "Connection inactive for" << delta << ", removing!";
            clearConnection();
            m_finder->startDiscovery();
        } else if (delta > CONN_WARNING) {
            qWarning() << "Connection inactive for" << delta;
        }
        return;
    }
    if (!found || panel->name().isEmpty()) {
        return;
    }
    m_finder->stopDiscovery();
    m_connecting = true;
    m_sendInterval = panel->isLcd5b() ? LCD5B_SEND_INTERVAL_MS : EINK_SEND_INTERVAL_MS;
    qDebug() << "Using state send interval of" << m_sendInterval << "ms for" << panel->name();
    m_device = panel->bleInfo();
    qDebug() << "Connecting to " << m_device.name() << ", valid" << m_device.isValid() << ", cached"
             << m_device.isCached();
    m_controller = QLowEnergyController::createCentral(m_device, this);
    connect(m_controller, &QLowEnergyController::stateChanged, this,
            &Panel::onControllerStateChanged);
    connect(m_controller, &QLowEnergyController::discoveryFinished, this,
            &Panel::onControllerServicesDiscovered);
    connect(m_controller, &QLowEnergyController::errorOccurred, this, &Panel::onControllerError);
    m_controller->connectToDevice();
}

void Panel::clearConnection()
{
    m_frameTransportSupported = false;
    m_bleFrameTransportReady = false;
    m_usingUsbFrames = false;
    m_usbFallbackTimer->stop();
    m_frameTransport.setReady(false);
    m_usbFrameTransport.stop();
    m_bleTileUpdatesSupported = false;
    if (m_service) {
        qDebug() << "clearing service";
        m_service->disconnect(this);
        m_service->deleteLater();
        m_service = nullptr;
    }
    if (m_controller) {
        qDebug() << "clearing controller";
        m_controller->disconnect(this);
        m_controller->disconnectFromDevice();
        m_controller->deleteLater();
        m_controller = nullptr;
    }
    m_device = QBluetoothDeviceInfo();
    m_connecting = false;
    m_lastSentFrame = {};
    m_hasSentFrame = false;
    m_lastLcdBacklightOnSent = -1;
}

void Panel::sendState()
{
    if (!m_controller || m_controller->state() == QLowEnergyController::UnconnectedState) {
        return;
    }
    if (!m_service || m_service->state() != QLowEnergyService::RemoteServiceDiscovered) {
        return;
    }
    sendLcdBacklightState();
    const bool lcd5b = m_device.name().startsWith(u"INKTF-5B-"_s);
    if (m_frameTransportSupported || (lcd5b && m_usingUsbFrames)) {
        if (lcd5b && !m_usingUsbFrames && !m_bleFrameTransportReady) {
            return;
        }
        PanelFrame frame = m_dashboard->renderFrame(lcd5b);
        const QByteArray &frameContent =
            lcd5b && !frame.rgb565.isEmpty() ? frame.rgb565 : frame.bytes;
        const QByteArray &lastFrameContent =
            lcd5b && !m_lastSentFrame.rgb565.isEmpty() ? m_lastSentFrame.rgb565
                                                       : m_lastSentFrame.bytes;
        if (!frame.bytes.isEmpty() &&
            (!m_hasSentFrame || frame.encoding != m_lastSentFrame.encoding ||
             frame.width != m_lastSentFrame.width || frame.height != m_lastSentFrame.height ||
             frameContent != lastFrameContent)) {
            if (lcd5b && m_usingUsbFrames) {
                m_usbFrameTransport.sendFrame(frame);
            } else {
                m_frameTransport.sendFrame(frame);
            }
            m_lastSentFrame = frame;
            m_hasSentFrame = true;
        }
        m_sendTimer->setInterval(m_sendInterval);
        m_sendTimer->start();
        return;
    }
    if (!m_state->dirty()) {
        return;
    }

    writeLine(TOPLINE_UUID, m_state->topLine());
    writeLine(MIDLINE_UUID, m_state->midLine());
    writeLine(BOTLINE_UUID, m_state->botLine());
    int fields = 0;
    int sparks = 0;
    for (auto field : m_state->fields()) {
        writeKeyVal(fields, field->key(), field->val());
        ++fields;
        if (field->depth() > 0) {
            writePoints(sparks, field);
            ++sparks;
        }
    }
    flushDisplay();

    m_sendTimer->setInterval(m_sendInterval);
    m_sendTimer->start();
}
