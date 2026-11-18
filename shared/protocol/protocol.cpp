#include "protocol.h"

#include <QJsonDocument>

namespace vp {

namespace {

// 大端写入：网络字节序与 x86 相反，手写移位比调 qToBigEndian 更不容易被端序宏绕晕
void appendU32BE(QByteArray &out, quint32 v)
{
    out.append(char((v >> 24) & 0xFF));
    out.append(char((v >> 16) & 0xFF));
    out.append(char((v >> 8) & 0xFF));
    out.append(char(v & 0xFF));
}

void appendU16BE(QByteArray &out, quint16 v)
{
    out.append(char((v >> 8) & 0xFF));
    out.append(char(v & 0xFF));
}

quint32 readU32BE(const uchar *p)
{
    return (quint32(p[0]) << 24) | (quint32(p[1]) << 16)
         | (quint32(p[2]) << 8)  |  quint32(p[3]);
}

quint16 readU16BE(const uchar *p)
{
    return quint16((quint32(p[0]) << 8) | quint32(p[1]));
}

} // namespace

QByteArray encodeFrame(quint16 cmd, const QJsonObject &body)
{
    // Compact 而非 Indented：帧头长度是按字节算的，多一个空格都会让两端算不一致
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    return encodeRawFrame(cmd, json);
}

QByteArray encodeRawFrame(quint16 cmd, const QByteArray &body)
{
    QByteArray out;
    out.reserve(kHeaderBytes + body.size());
    appendU32BE(out, quint32(body.size()) + 2u);   // len 不含自身这 4 字节，只算 cmd + body
    appendU16BE(out, cmd);
    out.append(body);
    return out;
}

QList<Frame> FrameDecoder::feed(const QByteArray &bytes)
{
    QList<Frame> out;
    if (!m_error.isEmpty())
        return out;                 // 已污染，等上层断开重连，不再假装能继续解析

    m_buf.append(bytes);
    int offset = 0;
    while (m_buf.size() - offset >= kHeaderBytes)
    {
        const uchar *p = reinterpret_cast<const uchar *>(m_buf.constData() + offset);
        const quint32 len = readU32BE(p);

        // 先卡上限再算总长度：超限时"继续等后续字节"就是内存炸弹
        if (len < 2 || len > kMaxFrameBytes)
        {
            m_error = QStringLiteral("非法帧长度: %1").arg(len);
            m_buf.clear();
            return out;
        }

        const int total = int(sizeof(quint32)) + int(len);
        if (m_buf.size() - offset < total)
            break;                  // 半包：保留字节，等下一次 readyRead

        Frame f;
        f.cmd  = readU16BE(p + 4);
        f.body = m_buf.mid(offset + kHeaderBytes, int(len) - 2);
        out.append(f);
        offset += total;
    }

    m_buf.remove(0, offset);        // 未消费的半包留在缓冲里
    return out;
}

bool FrameDecoder::hasError() const
{
    return !m_error.isEmpty();
}

QString FrameDecoder::errorString() const
{
    return m_error;
}

void FrameDecoder::reset()
{
    // 重连时复用同一个 decoder，错误状态必须能清掉，否则新连接一上来就拒收
    m_buf.clear();
    m_error.clear();
}

} // namespace vp
