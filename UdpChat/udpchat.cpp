#include "udpchat.h"
#include "protocol.h"

#include <QAbstractSocket>
#include <QDebug>
#include <QJsonObject>
#include <QNetworkAddressEntry>
#include <QNetworkInterface>
#include <QUdpSocket>
#include <QUuid>

UdpChat::UdpChat(QObject* parent)
    : QObject(parent)
{
}

QStringList UdpChat::localAddresses()
{
    QStringList result;
    const auto entries = QNetworkInterface::allAddresses();
    for (const QHostAddress& address : entries) {
        if (address.protocol() == QAbstractSocket::IPv4Protocol && !address.isLoopback())
            result << address.toString();
    }
    return result;
}

QList<QHostAddress> UdpChat::broadcastTargets()
{
    QList<QHostAddress> targets;

    // Добавляем адрес только один раз и пропускаем пустые адреса.
    const auto addTarget = [&targets](const QHostAddress& address) {
        if (!address.isNull() && !targets.contains(address))
            targets.append(address);
        };

    addTarget(QHostAddress::Broadcast);

    const auto interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface& iface : interfaces) {
        const auto flags = iface.flags();
        if (!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning))
            continue;
        if (flags & QNetworkInterface::IsLoopBack)
            continue;

        const auto entries = iface.addressEntries();
        for (const QNetworkAddressEntry& entry : entries) {
            if (entry.ip().protocol() != QAbstractSocket::IPv4Protocol)
                continue;
            addTarget(entry.broadcast());
        }
    }

    // Петля добавлена для проверки двух экземпляров на одной машине.
    addTarget(QHostAddress::LocalHost);
    return targets;
}

bool UdpChat::start(const QString& name, quint16 chatPort, QString* error)
{
    stop();

    m_name = name;
    m_id = QUuid::createUuid().toString(QUuid::WithoutBraces);

    m_chatSocket = new QUdpSocket(this);
    m_discoverySocket = new QUdpSocket(this);

    connect(m_chatSocket, &QUdpSocket::readyRead, this, &UdpChat::readChatSocket);
    connect(m_discoverySocket, &QUdpSocket::readyRead, this, &UdpChat::readDiscoverySocket);

    connect(m_chatSocket, &QUdpSocket::errorOccurred, this,
        [this](QAbstractSocket::SocketError) {
            emit networkError(QStringLiteral("Ошибка сокета чата: %1")
                .arg(m_chatSocket->errorString()));
        });
    connect(m_discoverySocket, &QUdpSocket::errorOccurred, this,
        [this](QAbstractSocket::SocketError) {
            emit networkError(QStringLiteral("Ошибка сокета обнаружения: %1")
                .arg(m_discoverySocket->errorString()));
        });

    // Личный порт занимается монопольно: занятый порт должен дать отказ.
    if (!m_chatSocket->bind(QHostAddress::AnyIPv4, chatPort, QUdpSocket::DontShareAddress)) {
        if (error)
            *error = QStringLiteral("Порт %1 занят или недоступен: %2")
            .arg(chatPort).arg(m_chatSocket->errorString());
        stop();
        return false;
    }

    // Порт обнаружения общий, поэтому привязка разделяемая.
    if (!m_discoverySocket->bind(QHostAddress::AnyIPv4, Protocol::kDiscoveryPort,
        QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        if (error)
            *error = QStringLiteral("Не удалось открыть порт обнаружения %1: %2")
            .arg(Protocol::kDiscoveryPort).arg(m_discoverySocket->errorString());
        stop();
        return false;
    }

    m_chatPort = chatPort;
    emit logLine(QStringLiteral("[BIND] чат на порту %1, обнаружение на порту %2")
        .arg(chatPort).arg(Protocol::kDiscoveryPort));
    discover();
    return true;
}

void UdpChat::stop()
{
    if (m_chatSocket)
        sendBye();

    if (m_chatSocket) {
        m_chatSocket->close();
        m_chatSocket->deleteLater();
        m_chatSocket = nullptr;
    }
    if (m_discoverySocket) {
        m_discoverySocket->close();
        m_discoverySocket->deleteLater();
        m_discoverySocket = nullptr;
    }
    m_chatPort = 0;
}

bool UdpChat::isRunning() const
{
    return m_chatSocket && m_chatSocket->state() == QAbstractSocket::BoundState;
}

bool UdpChat::send(const QJsonObject& packet, const QHostAddress& address, quint16 port)
{
    if (!m_chatSocket) {
        emit networkError(QStringLiteral("Сокет не создан: сначала запустите сеть"));
        return false;
    }

    const QByteArray datagram = Protocol::encode(packet);
    if (datagram.size() > Protocol::kMaxDatagramSize) {
        emit networkError(QStringLiteral("Пакет размером %1 байт превышает лимит %2 байт")
            .arg(datagram.size()).arg(Protocol::kMaxDatagramSize));
        return false;
    }

    const qint64 written = m_chatSocket->writeDatagram(datagram, address, port);
    if (written != datagram.size()) {
        emit networkError(QStringLiteral("Отправка на %1:%2 не выполнена: %3")
            .arg(address.toString()).arg(port)
            .arg(m_chatSocket->errorString()));
        return false;
    }
    return true;
}

void UdpChat::discover()
{
    if (!isRunning())
        return;

    QJsonObject packet;
    packet[QStringLiteral("type")] = QStringLiteral("hello");
    packet[QStringLiteral("id")] = m_id;
    packet[QStringLiteral("name")] = m_name;
    packet[QStringLiteral("port")] = int(m_chatPort);

    const auto targets = broadcastTargets();
    for (const QHostAddress& address : targets)
        send(packet, address, Protocol::kDiscoveryPort);

    emit logLine(QStringLiteral("[DISCOVER] объявление разослано на %1 адресов")
        .arg(targets.size()));
}

void UdpChat::sendBye()
{
    if (!isRunning())
        return;

    QJsonObject packet;
    packet[QStringLiteral("type")] = QStringLiteral("bye");
    packet[QStringLiteral("id")] = m_id;
    packet[QStringLiteral("name")] = m_name;

    const auto targets = broadcastTargets();
    for (const QHostAddress& address : targets)
        send(packet, address, Protocol::kDiscoveryPort);
    emit logLine(QStringLiteral("[BYE] отправлено прощание"));
}

QString UdpChat::sendMessage(const QHostAddress& address, quint16 port,
    const QString& text, bool requestAck, QString* error)
{
    if (!isRunning()) {
        if (error)
            *error = QStringLiteral("Сеть не запущена");
        return QString();
    }
    if (text.trimmed().isEmpty()) {
        if (error)
            *error = QStringLiteral("Пустое сообщение не отправляется");
        return QString();
    }

    const QString messageId = QUuid::createUuid().toString(QUuid::WithoutBraces);

    QJsonObject packet;
    packet[QStringLiteral("type")] = QStringLiteral("msg");
    packet[QStringLiteral("id")] = m_id;
    packet[QStringLiteral("name")] = m_name;
    packet[QStringLiteral("port")] = int(m_chatPort);
    packet[QStringLiteral("msgId")] = messageId;
    packet[QStringLiteral("text")] = text;
    packet[QStringLiteral("ack")] = requestAck;

    if (!send(packet, address, port)) {
        if (error)
            *error = QStringLiteral("Сообщение не отправлено, подробности в журнале");
        return QString();
    }

    emit logLine(QStringLiteral("[SEND] %1:%2, %3 байт, код %4")
        .arg(address.toString()).arg(port)
        .arg(Protocol::encode(packet).size()).arg(messageId.left(8)));
    return messageId;
}

void UdpChat::readChatSocket() { readSocket(m_chatSocket); }
void UdpChat::readDiscoverySocket() { readSocket(m_discoverySocket); }

void UdpChat::readSocket(QUdpSocket* socket)
{
    if (!socket)
        return;

    // Один сигнал готовности может означать несколько датаграмм.
    while (socket->hasPendingDatagrams()) {
        QByteArray buffer(int(socket->pendingDatagramSize()), Qt::Uninitialized);
        QHostAddress sender;
        quint16 senderPort = 0;

        const qint64 read = socket->readDatagram(buffer.data(), buffer.size(),
            &sender, &senderPort);
        if (read < 0) {
            emit networkError(QStringLiteral("Приём не удался: %1")
                .arg(socket->errorString()));
            continue;
        }
        buffer.resize(int(read));

        QJsonObject packet;
        QString parseProblem;
        if (!Protocol::decode(buffer, &packet, &parseProblem)) {
            emit logLine(QStringLiteral("[DROP] от %1: %2")
                .arg(sender.toString(), parseProblem));
            continue;
        }
        handlePacket(packet, sender, senderPort);
    }
}

void UdpChat::handlePacket(const QJsonObject& packet, const QHostAddress& sender,
    quint16 senderPort)
{
    const QString senderId = packet.value(QStringLiteral("id")).toString();
    if (senderId == m_id)
        return; // собственные широковещательные пакеты

    const QString type = packet.value(QStringLiteral("type")).toString();
    const QString senderName = packet.value(QStringLiteral("name")).toString();

    // Порт чата берём из пакета; если поля нет, используем порт источника датаграммы.
    const int declaredPort = packet.value(QStringLiteral("port")).toInt(0);
    const quint16 senderChatPort = declaredPort > 0 ? quint16(declaredPort) : senderPort;

    if (type == QLatin1String("hello")) {
        emit peerFound(senderId, senderName, sender, senderChatPort);
        emit logLine(QStringLiteral("[HELLO] %1 (%2:%3)")
            .arg(senderName, sender.toString()).arg(senderChatPort));

        QJsonObject answer;
        answer[QStringLiteral("type")] = QStringLiteral("hello_ack");
        answer[QStringLiteral("id")] = m_id;
        answer[QStringLiteral("name")] = m_name;
        answer[QStringLiteral("port")] = int(m_chatPort);
        send(answer, sender, senderChatPort);
        return;
    }

    if (type == QLatin1String("hello_ack")) {
        emit peerFound(senderId, senderName, sender, senderChatPort);
        emit logLine(QStringLiteral("[HELLO_ACK] %1 (%2:%3)")
            .arg(senderName, sender.toString()).arg(senderChatPort));
        return;
    }

    if (type == QLatin1String("msg")) {
        const QString messageId = packet.value(QStringLiteral("msgId")).toString();
        emit messageReceived(senderName,
            packet.value(QStringLiteral("text")).toString(),
            sender, senderChatPort, messageId);
        emit logLine(QStringLiteral("[RECV] от %1, код %2")
            .arg(senderName, messageId.left(8)));

        if (packet.value(QStringLiteral("ack")).toBool()) {
            QJsonObject confirmation;
            confirmation[QStringLiteral("type")] = QStringLiteral("ack");
            confirmation[QStringLiteral("id")] = m_id;
            confirmation[QStringLiteral("ackFor")] = messageId;
            send(confirmation, sender, senderChatPort);
        }
        return;
    }

    if (type == QLatin1String("ack")) {
        const QString messageId = packet.value(QStringLiteral("ackFor")).toString();
        emit deliveryConfirmed(messageId);
        emit logLine(QStringLiteral("[ACK] подтверждена доставка, код %1")
            .arg(messageId.left(8)));
        return;
    }

    if (type == QLatin1String("bye")) {
        emit peerLeft(senderId, senderName);
        emit logLine(QStringLiteral("[BYE] %1 покинул сеть").arg(senderName));
        return;
    }

    emit logLine(QStringLiteral("[DROP] неизвестный тип пакета: %1").arg(type));
}