#include "frame-transport.hpp"

#include <limits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <QDebug>
#include <QVector>

namespace
{
constexpr qsizetype BLE_FRAME_CHUNK_SIZE = 244;
constexpr int LCD_TILE_SIZE = 8;
constexpr qsizetype TILE_UPDATE_HEADER_SIZE = 10;
constexpr qsizetype TILE_UPDATE_COMMIT_SIZE = 3;
constexpr qsizetype TILE_PACKET_HEADER_SIZE = 9;
constexpr int TILE_UPDATE_FULL_FRAME_THRESHOLD_PERCENT = 80;
// longest the panel may go quiet while it takes in or draws a frame
constexpr int USB_FRAME_PROGRESS_TIMEOUT_MS = 5000;
// after this many failed frames in a row, leave USB alone for a while so frames go over BLE
constexpr int USB_MAX_FAILED_FRAMES = 2;
constexpr int USB_FAILED_RETRY_MS = 60000;
// Drawing a JPEG takes the panel at least 0.4s longer than drawing tiles, enough to send this much
// more data. The panel can take up to 512 KB in one go.
constexpr qsizetype USB_TILE_EXTRA_BYTES = 128 * 1024;
constexpr qsizetype USB_MAX_TILE_BYTES = 512 * 1024;
constexpr qsizetype USB_TILE_RECORD_SIZE = 2 + LCD_TILE_SIZE * LCD_TILE_SIZE * 2;

void appendUint16(QByteArray &bytes, quint16 value)
{
    bytes.append(char(value & 0xFF));
    bytes.append(char((value >> 8) & 0xFF));
}

quint32 crc32(const QByteArray &bytes)
{
    quint32 crc = 0xFFFFFFFFU;
    for (const char byte : bytes) {
        crc ^= static_cast<quint8>(byte);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xEDB88320U : 0U);
        }
    }
    return ~crc;
}

// Finds the tiles that differ between two frames. Returns false if they can't be compared or more
// than maxTiles changed.
bool findChangedTiles(const PanelFrame &previousFrame, const PanelFrame &frame, qsizetype maxTiles,
                      QVector<quint16> &changedTiles)
{
    if (frame.encoding != PanelFrame::Encoding::Jpeg ||
        previousFrame.encoding != PanelFrame::Encoding::Jpeg ||
        frame.width != previousFrame.width || frame.height != previousFrame.height ||
        frame.width % LCD_TILE_SIZE != 0 || frame.height % LCD_TILE_SIZE != 0 ||
        frame.rgb565.size() != static_cast<qsizetype>(frame.width) * frame.height * 2 ||
        previousFrame.rgb565.size() != frame.rgb565.size()) {
        return false;
    }
    const char *current = frame.rgb565.constData();
    const char *previous = previousFrame.rgb565.constData();
    const qsizetype rowBytes = static_cast<qsizetype>(frame.width) * 2;
    const int tileColumns = frame.width / LCD_TILE_SIZE;
    for (int y = 0; y < frame.height; y += LCD_TILE_SIZE) {
        for (int x = 0; x < frame.width; x += LCD_TILE_SIZE) {
            bool changed = false;
            for (int row = 0; row < LCD_TILE_SIZE && !changed; ++row) {
                const qsizetype offset = static_cast<qsizetype>(y + row) * rowBytes +
                                         static_cast<qsizetype>(x) * 2;
                changed = std::memcmp(current + offset, previous + offset, LCD_TILE_SIZE * 2) != 0;
            }
            if (!changed) {
                continue;
            }
            if (changedTiles.size() >= maxTiles) {
                return false;
            }
            changedTiles.append(static_cast<quint16>((y / LCD_TILE_SIZE) * tileColumns +
                                                     x / LCD_TILE_SIZE));
        }
    }
    return true;
}

void appendTilePixels(QByteArray &bytes, const PanelFrame &frame, quint16 tileIndex)
{
    const int tileColumns = frame.width / LCD_TILE_SIZE;
    const qsizetype rowBytes = static_cast<qsizetype>(frame.width) * 2;
    const qsizetype start =
        static_cast<qsizetype>(tileIndex / tileColumns) * LCD_TILE_SIZE * rowBytes +
        static_cast<qsizetype>(tileIndex % tileColumns) * LCD_TILE_SIZE * 2;
    for (int row = 0; row < LCD_TILE_SIZE; ++row) {
        bytes.append(frame.rgb565.constData() + start + row * rowBytes, LCD_TILE_SIZE * 2);
    }
}

bool isEsp32SerialPort(const QSerialPortInfo &port)
{
    if (port.hasVendorIdentifier()) {
        const quint16 vendor = port.vendorIdentifier();
        if (vendor == 0x303A || vendor == 0x10C4 || vendor == 0x1A86) {
            return true;
        }
    }
    const QString description =
        port.description() + QStringLiteral(" ") + port.manufacturer();
    return description.contains(QStringLiteral("Espressif"), Qt::CaseInsensitive) ||
           description.contains(QStringLiteral("ESP32"), Qt::CaseInsensitive) ||
           description.contains(QStringLiteral("USB JTAG"), Qt::CaseInsensitive) ||
           description.contains(QStringLiteral("Waveshare"), Qt::CaseInsensitive) ||
           description.contains(QStringLiteral("CP210"), Qt::CaseInsensitive) ||
           description.contains(QStringLiteral("CH340"), Qt::CaseInsensitive) ||
           description.contains(QStringLiteral("CH910"), Qt::CaseInsensitive);
}
}

BleFrameTransport::BleFrameTransport(PacketWriter writer)
    : m_writer(std::move(writer))
{
}

void BleFrameTransport::setReady(bool ready)
{
    if (m_ready == ready) {
        if (!ready) {
            m_packets.clear();
            m_inFlight = false;
            m_hasPendingFrame = false;
            m_pendingFrame = {};
            m_hasDisplayedFrame = false;
            m_displayedFrame = {};
            m_hasInFlightFrame = false;
            m_inFlightFrame = {};
            m_tileUpdatesSupported = false;
        }
        return;
    }
    m_ready = ready;
    if (!ready) {
        m_packets.clear();
        m_inFlight = false;
        m_hasPendingFrame = false;
        m_pendingFrame = {};
        m_hasDisplayedFrame = false;
        m_displayedFrame = {};
        m_hasInFlightFrame = false;
        m_inFlightFrame = {};
        m_tileUpdatesSupported = false;
        return;
    }
    if (m_hasPendingFrame) {
        const PanelFrame pending = std::move(m_pendingFrame);
        m_hasPendingFrame = false;
        enqueueFrame(pending);
    }
    pump();
}

void BleFrameTransport::sendFrame(const PanelFrame &frame)
{
    if (frame.bytes.isEmpty() || frame.width == 0 || frame.height == 0 ||
        frame.bytes.size() > std::numeric_limits<uint32_t>::max()) {
        return;
    }
    if (!m_ready || m_inFlight) {
        m_pendingFrame = frame;
        m_hasPendingFrame = true;
        return;
    }
    m_packets.clear();
    enqueueFrame(frame);
    pump();
}

void BleFrameTransport::writeCompleted()
{
    if (!m_inFlight) {
        return;
    }
    m_inFlight = false;
    if (!m_packets.isEmpty()) {
        m_packets.dequeue();
    }
    if (m_packets.isEmpty()) {
        if (m_hasInFlightFrame) {
            m_displayedFrame = std::move(m_inFlightFrame);
            m_hasDisplayedFrame = true;
            m_hasInFlightFrame = false;
        }
        if (m_hasPendingFrame) {
            const PanelFrame pending = std::move(m_pendingFrame);
            m_hasPendingFrame = false;
            enqueueFrame(pending);
        }
    }
    pump();
}

void BleFrameTransport::enqueueFrame(const PanelFrame &frame)
{
    m_packets.clear();
    m_inFlightFrame = frame;
    m_hasInFlightFrame = true;
    if (enqueueTileUpdate(frame)) {
        return;
    }
    enqueueFullFrame(frame);
}

bool BleFrameTransport::enqueueTileUpdate(const PanelFrame &frame)
{
    if (!m_tileUpdatesSupported || !m_hasDisplayedFrame) {
        return false;
    }
    constexpr qsizetype tilePacketSize =
        TILE_PACKET_HEADER_SIZE + LCD_TILE_SIZE * LCD_TILE_SIZE * 2;
    constexpr qsizetype overhead = TILE_UPDATE_HEADER_SIZE + TILE_UPDATE_COMMIT_SIZE;
    // stay below the threshold, otherwise the full frame is the better deal
    const qsizetype maxBytes =
        (frame.bytes.size() * TILE_UPDATE_FULL_FRAME_THRESHOLD_PERCENT - 1) / 100;
    QVector<quint16> changedTiles;
    if (!findChangedTiles(m_displayedFrame, frame,
                          qMax<qsizetype>(0, maxBytes - overhead) / tilePacketSize,
                          changedTiles)) {
        return false;
    }
    const int tileColumns = frame.width / LCD_TILE_SIZE;
    const qsizetype tileUpdateBytes = overhead + changedTiles.size() * tilePacketSize;

    if (changedTiles.isEmpty()) {
        // The rendered pixels are unchanged even if their JPEG encoding differs.
        m_displayedFrame = frame;
        m_hasDisplayedFrame = true;
        m_hasInFlightFrame = false;
        return true;
    }

    QByteArray begin;
    begin.reserve(TILE_UPDATE_HEADER_SIZE);
    begin.append(char(0x07)); // TILE_BEGIN
    appendUint16(begin, frame.width);
    appendUint16(begin, frame.height);
    begin.append(char(LCD_TILE_SIZE));
    appendUint16(begin, static_cast<quint16>(changedTiles.size()));
    appendUint16(begin, m_nextUpdateId);
    m_packets.enqueue(std::move(begin));
    for (const quint16 tileIndex : changedTiles) {
        const int x = (tileIndex % tileColumns) * LCD_TILE_SIZE;
        const int y = (tileIndex / tileColumns) * LCD_TILE_SIZE;
        QByteArray packet;
        packet.reserve(TILE_PACKET_HEADER_SIZE + LCD_TILE_SIZE * LCD_TILE_SIZE * 2);
        packet.append(char(0x08)); // TILE_DATA
        appendUint16(packet, m_nextUpdateId);
        appendUint16(packet, static_cast<quint16>(x));
        appendUint16(packet, static_cast<quint16>(y));
        packet.append(char(LCD_TILE_SIZE));
        packet.append(char(LCD_TILE_SIZE));
        appendTilePixels(packet, frame, tileIndex);
        m_packets.enqueue(std::move(packet));
    }
    QByteArray commit;
    commit.append(char(0x09)); // TILE_SHOW
    appendUint16(commit, m_nextUpdateId);
    m_packets.enqueue(std::move(commit));
    qDebug() << "queued LCD tile update" << frame.width << "x" << frame.height << "with"
             << changedTiles.size() << "tiles (" << tileUpdateBytes << "bytes)";
    ++m_nextUpdateId;
    return true;
}

void BleFrameTransport::enqueueFullFrame(const PanelFrame &frame)
{
    const bool jpeg = frame.encoding == PanelFrame::Encoding::Jpeg;
    QByteArray begin;
    begin.append(char(jpeg ? 0x04 : 0x00));
    begin.append(char(frame.width & 0xFF));
    begin.append(char((frame.width >> 8) & 0xFF));
    begin.append(char(frame.height & 0xFF));
    begin.append(char((frame.height >> 8) & 0xFF));
    if (jpeg) {
        const auto size = static_cast<uint32_t>(frame.bytes.size());
        begin.append(char(size & 0xFF));
        begin.append(char((size >> 8) & 0xFF));
        begin.append(char((size >> 16) & 0xFF));
        begin.append(char((size >> 24) & 0xFF));
    }
    m_packets.enqueue(std::move(begin));

    const char dataOpcode = char(jpeg ? 0x05 : 0x01);
    for (qsizetype offset = 0; offset < frame.bytes.size(); offset += BLE_FRAME_CHUNK_SIZE) {
        QByteArray packet;
        packet.reserve(5 + BLE_FRAME_CHUNK_SIZE);
        packet.append(dataOpcode);
        const auto byteOffset = static_cast<uint32_t>(offset);
        packet.append(char(byteOffset & 0xFF));
        packet.append(char((byteOffset >> 8) & 0xFF));
        packet.append(char((byteOffset >> 16) & 0xFF));
        packet.append(char((byteOffset >> 24) & 0xFF));
        packet.append(frame.bytes.constData() + offset,
                      qMin(BLE_FRAME_CHUNK_SIZE, frame.bytes.size() - offset));
        m_packets.enqueue(std::move(packet));
    }
    m_packets.enqueue(QByteArray(1, char(jpeg ? 0x06 : 0x02)));

    qDebug() << "queued" << (jpeg ? "color JPEG" : "monochrome") << "dashboard frame"
             << frame.width << "x" << frame.height << "(" << frame.bytes.size() << "bytes) in"
             << m_packets.size() - 2 << "chunks";
}

void BleFrameTransport::pump()
{
    if (!m_ready || m_inFlight || m_packets.isEmpty() || !m_writer) {
        return;
    }
    m_inFlight = true;
    m_writer(m_packets.head());
}

UsbFrameTransport::UsbFrameTransport(QObject *parent)
    : QObject(parent)
{
    m_probeTimer.setSingleShot(true);
    m_helloTimer.setInterval(250);
    m_pingTimer.setInterval(15000);
    m_pingResponseTimer.setSingleShot(true);
    m_retryTimer.setSingleShot(true);
    m_frameTimer.setSingleShot(true);
    connect(&m_probeTimer, &QTimer::timeout, this, &UsbFrameTransport::handleProbeTimeout);
    connect(&m_helloTimer, &QTimer::timeout, this, &UsbFrameTransport::handleHelloTimer);
    connect(&m_pingTimer, &QTimer::timeout, this, &UsbFrameTransport::handlePingTimer);
    connect(&m_pingResponseTimer, &QTimer::timeout, this,
            &UsbFrameTransport::handlePingResponseTimeout);
    connect(&m_retryTimer, &QTimer::timeout, this, &UsbFrameTransport::handleRetryTimer);
    connect(&m_frameTimer, &QTimer::timeout, this, &UsbFrameTransport::handleFrameTimeout);
}

void UsbFrameTransport::probePanel(const QString &panelName)
{
    if (m_expectedPanelName != panelName) {
        stop();
        m_expectedPanelName = panelName;
    }
    if (m_expectedPanelName.isEmpty()) {
        return;
    }
    m_ready = true;
    if (!m_connected && !m_probeTimer.isActive() && !m_retryTimer.isActive()) {
        beginProbeCycle();
    }
}

void UsbFrameTransport::stop()
{
    m_ready = false;
    m_probeTimer.stop();
    m_helloTimer.stop();
    m_pingTimer.stop();
    m_pingResponseTimer.stop();
    m_retryTimer.stop();
    m_frameTimer.stop();
    closePort();
    m_candidates.clear();
    m_readBuffer.clear();
    m_sentSize = 0;
    m_inFlight = false;
    m_retryPending = false;
    m_retryCount = 0;
    m_failedFrames = 0;
    m_hasPendingFrame = false;
    m_pendingFrame = {};
    m_inFlightFrame = {};
}

void UsbFrameTransport::setReady(bool ready)
{
    if (ready) {
        m_ready = true;
        if (!m_expectedPanelName.isEmpty() && !m_connected) {
            beginProbeCycle();
        }
    } else {
        stop();
    }
}

void UsbFrameTransport::sendFrame(const PanelFrame &frame)
{
    if (frame.encoding != PanelFrame::Encoding::Jpeg || frame.bytes.isEmpty() ||
        frame.width == 0 || frame.height == 0 ||
        static_cast<quint64>(frame.bytes.size()) > std::numeric_limits<quint32>::max()) {
        return;
    }
    if (!m_ready || !m_connected || m_inFlight || m_retryPending) {
        m_pendingFrame = frame;
        m_hasPendingFrame = true;
        return;
    }
    m_retryCount = 0;
    sendFrameNow(frame);
}

void UsbFrameTransport::beginProbeCycle()
{
    if (!m_ready || m_connected || m_expectedPanelName.isEmpty()) {
        return;
    }
    closePort();
    m_candidates.clear();
    for (const auto &candidate : QSerialPortInfo::availablePorts()) {
        if (isEsp32SerialPort(candidate)) {
            m_candidates.append(candidate);
        }
    }
    m_candidateIndex = 0;
    tryNextPort();
}

void UsbFrameTransport::tryNextPort()
{
    m_probeTimer.stop();
    m_helloTimer.stop();
    closePort();
    if (!m_ready) {
        return;
    }
    if (m_candidateIndex >= m_candidates.size()) {
        m_retryTimer.start(3000);
        return;
    }

    const QSerialPortInfo info = m_candidates.at(m_candidateIndex++);
    m_port = new QSerialPort(info, this);
    m_port->setBaudRate(QSerialPort::Baud115200);
    if (!m_port->open(QIODevice::ReadWrite)) {
        qDebug() << "could not open candidate LCD USB port" << info.portName()
                 << m_port->errorString();
        m_port->deleteLater();
        m_port = nullptr;
        tryNextPort();
        return;
    }
    connect(m_port, &QSerialPort::readyRead, this, &UsbFrameTransport::handleReadyRead);
    connect(m_port, &QSerialPort::errorOccurred, this, &UsbFrameTransport::handlePortError);
    qDebug() << "probing LCD USB port" << info.portName();
    m_readBuffer.clear();
    sendHello();
    m_helloTimer.start();
    m_probeTimer.start(2500);
}

void UsbFrameTransport::closePort()
{
    const bool wasConnected = m_connected;
    m_connected = false;
    m_hasDisplayedFrame = false;
    m_displayedFrame = {};
    if (m_port) {
        disconnect(m_port, nullptr, this, nullptr);
        m_port->close();
        m_port->deleteLater();
        m_port = nullptr;
    }
    if (wasConnected) {
        emit panelConnectionChanged(false);
    }
}

void UsbFrameTransport::sendHello()
{
    if (m_port && m_port->isOpen() && !m_connected) {
        m_port->write("\nINKTF_USB_HELLO\n");
    }
}

void UsbFrameTransport::handleReadyRead()
{
    if (!m_port) {
        return;
    }
    m_readBuffer.append(m_port->readAll());
    while (true) {
        const qsizetype newline = m_readBuffer.indexOf('\n');
        if (newline < 0) {
            if (m_readBuffer.size() > 4096) {
                m_readBuffer.clear();
            }
            return;
        }
        QByteArray line = m_readBuffer.left(newline).trimmed();
        m_readBuffer.remove(0, newline + 1);
        processLine(line);
    }
}

void UsbFrameTransport::processLine(const QByteArray &line)
{
    static const QByteArray panelPrefix("INKTF_USB_PANEL ");
    const qsizetype panelPrefixIndex = line.indexOf(panelPrefix);
    if (panelPrefixIndex >= 0) {
        const QList<QByteArray> fields =
            line.mid(panelPrefixIndex + panelPrefix.size()).split(' ');
        const QString panelName = QString::fromUtf8(fields.first());
        if (panelName != m_expectedPanelName) {
            qDebug() << "USB panel identity mismatch:" << panelName << "expected"
                     << m_expectedPanelName;
            tryNextPort();
            return;
        }
        if (!fields.contains("chunked")) {
            // older firmware loses data when a frame is sent in one go
            qWarning() << "LCD firmware is too old for USB frames, please update it";
            stop();
            return;
        }
        m_probeTimer.stop();
        m_helloTimer.stop();
        m_retryTimer.stop();
        if (m_connected) {
            return; // a late reply to one of several hellos
        }
        m_connected = true;
        qInfo() << "USB frame transport connected to" << panelName;
        emit panelConnectionChanged(true);
        emit linkActivity();
        m_pingResponseTimer.stop();
        m_pingTimer.start();
        if (m_hasPendingFrame && !m_inFlight) {
            PanelFrame pending = std::move(m_pendingFrame);
            m_hasPendingFrame = false;
            m_retryCount = 0;
            sendFrameNow(pending);
        }
        return;
    }
    if (line.contains("INKTF_USB_PONG")) {
        m_pingResponseTimer.stop();
        emit linkActivity();
        return;
    }
    static const QByteArray readyPrefix("INKTF_USB_READY ");
    const qsizetype readyPrefixIndex = line.indexOf(readyPrefix);
    if (readyPrefixIndex >= 0) {
        sendChunk(line.mid(readyPrefixIndex + readyPrefix.size()).split(' '));
        return;
    }
    static const QByteArray ackPrefix("INKTF_USB_ACK ");
    const qsizetype ackPrefixIndex = line.indexOf(ackPrefix);
    if (ackPrefixIndex >= 0) {
        const QList<QByteArray> fields = line.mid(ackPrefixIndex + ackPrefix.size()).split(' ');
        if (fields.size() >= 2 && m_inFlight &&
            fields.at(0).toUInt() == m_inFlightSequence) {
            emit linkActivity();
            finishFrame(fields.at(1).startsWith("OK"));
        }
    }
}

void UsbFrameTransport::sendFrameNow(const PanelFrame &frame)
{
    if (!m_connected || !m_port || !m_port->isOpen()) {
        m_pendingFrame = frame;
        m_hasPendingFrame = true;
        return;
    }
    // If only part of the picture changed, send just that. The panel draws it far quicker too.
    QVector<quint16> tiles;
    const qsizetype maxTiles =
        qMin(frame.bytes.size() + USB_TILE_EXTRA_BYTES, USB_MAX_TILE_BYTES) / USB_TILE_RECORD_SIZE;
    const bool sendTiles =
        m_hasDisplayedFrame && findChangedTiles(m_displayedFrame, frame, maxTiles, tiles);
    if (sendTiles && tiles.isEmpty()) {
        return; // already on the panel
    }
    if (sendTiles) {
        m_inFlightPayload.clear();
        m_inFlightPayload.reserve(tiles.size() * USB_TILE_RECORD_SIZE);
        for (const quint16 tileIndex : tiles) {
            appendUint16(m_inFlightPayload, tileIndex);
            appendTilePixels(m_inFlightPayload, frame, tileIndex);
        }
    } else {
        m_inFlightPayload = frame.bytes;
    }
    m_pingResponseTimer.stop();
    m_inFlightFrame = frame;
    m_inFlight = true;
    m_inFlightSequence = m_nextSequence++;
    m_sentSize = 0;
    // starts on a new line in case the panel is left with part of an earlier frame
    const QByteArray header = QStringLiteral("\n%1 %2 %3 %4 %5 %6\n")
                                  .arg(sendTiles ? QStringLiteral("INKTF_USB_TILES")
                                                 : QStringLiteral("INKTF_USB_FRAME"))
                                  .arg(static_cast<qulonglong>(m_inFlightSequence))
                                  .arg(static_cast<qulonglong>(frame.width))
                                  .arg(static_cast<qulonglong>(frame.height))
                                  .arg(static_cast<qulonglong>(m_inFlightPayload.size()))
                                  .arg(static_cast<qulonglong>(crc32(m_inFlightPayload)))
                                  .toLatin1();
    qDebug() << "sending LCD" << (sendTiles ? "tile update" : "JPEG frame") << "over USB"
             << frame.width << "x" << frame.height << m_inFlightPayload.size() << "bytes";
    m_frameTimer.start(USB_FRAME_PROGRESS_TIMEOUT_MS);
    if (m_port->write(header) < 0) {
        finishFrame(false);
    }
}

// The panel can only buffer a few KB, so it asks for the frame piece by piece:
// "INKTF_USB_READY <sequence> <offset> <length>"
void UsbFrameTransport::sendChunk(const QList<QByteArray> &request)
{
    if (request.size() < 3 || !m_inFlight || !m_port ||
        request.at(0).toUInt() != m_inFlightSequence) {
        return;
    }
    const qsizetype offset = request.at(1).toLongLong();
    const qsizetype length = request.at(2).toLongLong();
    if (offset != m_sentSize || length <= 0 ||
        length > m_inFlightPayload.size() - offset) {
        return; // the panel repeats itself if we're slow, this one was already sent
    }
    m_sentSize += length;
    m_frameTimer.start(USB_FRAME_PROGRESS_TIMEOUT_MS);
    emit linkActivity();
    if (m_port->write(m_inFlightPayload.constData() + offset, length) != length) {
        finishFrame(false);
    }
}

void UsbFrameTransport::finishFrame(bool success)
{
    if (!m_inFlight) {
        return;
    }
    m_frameTimer.stop();
    m_inFlightPayload.clear();
    // after a failure we don't know what's on the panel, so the next frame is sent in full
    m_hasDisplayedFrame = success;
    m_displayedFrame = success ? m_inFlightFrame : PanelFrame();
    if (!success && m_retryCount == 0 && m_connected) {
        m_retryCount = 1;
        m_inFlight = false;
        m_retryPending = true;
        m_retryTimer.start(250);
        return;
    }
    m_inFlight = false;
    m_retryPending = false;
    m_inFlightFrame = {};
    m_retryCount = 0;
    m_failedFrames = success ? 0 : m_failedFrames + 1;
    if (m_failedFrames >= USB_MAX_FAILED_FRAMES) {
        qWarning() << "LCD USB frames keep failing, giving USB a rest";
        m_failedFrames = 0;
        m_hasPendingFrame = false;
        m_pendingFrame = {};
        m_pingTimer.stop();
        m_pingResponseTimer.stop();
        m_retryTimer.start(USB_FAILED_RETRY_MS);
        closePort();
        return;
    }
    emit frameFinished(success);
    if (m_hasPendingFrame && m_connected) {
        PanelFrame pending = std::move(m_pendingFrame);
        m_hasPendingFrame = false;
        sendFrameNow(pending);
    }
}

void UsbFrameTransport::handlePortError(QSerialPort::SerialPortError error)
{
    if (error == QSerialPort::NoError) {
        return;
    }
    if (error == QSerialPort::ResourceError || error == QSerialPort::DeviceNotFoundError) {
        qWarning() << "LCD USB serial port disconnected"
                   << (m_port ? m_port->errorString() : QString());
        m_probeTimer.stop();
        m_helloTimer.stop();
        m_pingTimer.stop();
        m_pingResponseTimer.stop();
        m_frameTimer.stop();
        m_inFlight = false;
        m_retryPending = false;
        m_hasPendingFrame = false;
        m_pendingFrame = {};
        m_inFlightFrame = {};
        closePort();
        if (m_ready) {
            m_retryTimer.start(1000);
        }
    }
}

void UsbFrameTransport::handleProbeTimeout()
{
    if (!m_connected) {
        tryNextPort();
    }
}

void UsbFrameTransport::handleHelloTimer()
{
    sendHello();
}

void UsbFrameTransport::handlePingTimer()
{
    if (m_connected && m_port && !m_inFlight && !m_retryPending && !m_hasPendingFrame) {
        if (m_port->write("\nINKTF_USB_PING\n") >= 0) {
            m_pingResponseTimer.start(5000);
        }
    }
}

void UsbFrameTransport::handlePingResponseTimeout()
{
    if (!m_connected) {
        return;
    }
    qWarning() << "LCD USB panel stopped responding";
    m_pingTimer.stop();
    m_frameTimer.stop();
    m_inFlight = false;
    m_retryPending = false;
    m_hasPendingFrame = false;
    m_inFlightFrame = {};
    m_pendingFrame = {};
    closePort();
    if (m_ready) {
        m_retryTimer.start(1000);
    }
}

void UsbFrameTransport::handleRetryTimer()
{
    if (!m_ready) {
        return;
    }
    if (m_retryPending && m_connected) {
        m_retryPending = false;
        sendFrameNow(m_inFlightFrame);
        return;
    }
    if (!m_connected) {
        beginProbeCycle();
    }
}

void UsbFrameTransport::handleFrameTimeout()
{
    finishFrame(false);
}
