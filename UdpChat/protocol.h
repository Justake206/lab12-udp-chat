#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <QByteArray>
#include <QJsonObject>
#include <QString>

// Одна датаграмма = одно JSON-сообщение прикладного протокола.
namespace Protocol
{
	constexpr quint16 kDefaultChatPort = 45454; // личный порт первого экземпляра
	constexpr quint16 kDiscoveryPort = 45455; // общий порт обнаружения
	constexpr int kMaxDatagramSize = 1400;  // запас против фрагментации при MTU 1500

	QByteArray encode(const QJsonObject& packet);
	bool decode(const QByteArray& datagram, QJsonObject* packet, QString* error);
} // namespace Protocol

#endif // PROTOCOL_H