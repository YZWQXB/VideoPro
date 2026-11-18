#include "crypto.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QPasswordDigestor>
#include <QRandomGenerator>

namespace crypto {

QString randomHex(int bytes)
{
    const int count = qMax(1, bytes);
    QByteArray buf(count, Qt::Uninitialized);
    for (int i = 0; i < count; ++i)
        buf[i] = char(QRandomGenerator::global()->bounded(256));
    return QString::fromLatin1(buf.toHex());
}

QString sha256Hex(const QByteArray &data)
{
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

QString pbkdf2Hex(const QString &authKey, const QString &saltHex, int iterations)
{
    const QByteArray salt = QByteArray::fromHex(saltHex.toLatin1());
    const QByteArray key = QPasswordDigestor::deriveKeyPbkdf2(
                QCryptographicHash::Sha256,
                authKey.toUtf8(),
                salt,
                iterations,
                32);
    return QString::fromLatin1(key.toHex());
}

bool safeEquals(const QString &lhs, const QString &rhs)
{
    // 长度不一致直接判否（长度本身不是秘密），长度一致时逐字节异或累积
    if (lhs.size() != rhs.size())
        return false;

    quint8 diff = 0;
    const QByteArray a = lhs.toLatin1();
    const QByteArray b = rhs.toLatin1();
    for (int i = 0; i < a.size(); ++i)
        diff |= quint8(a.at(i) ^ b.at(i));
    return diff == 0;
}

} // namespace crypto
