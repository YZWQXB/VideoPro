#include <QtTest>
#include <QJsonDocument>
#include <QJsonObject>

#include "protocol.h"

// 分帧协议的硬契约测试。
// 两端各写一套编解码是"客户端能发、服务端解不出"的根源，
// 所以这里把字节序、粘包、半包、非法长度全部钉死。
class TstProtocol : public QObject
{
    Q_OBJECT

private slots:
    void encodeHeaderIsBigEndian();
    void decodeSingleFrame();
    void decodeTwoFramesInOneFeed();   // 粘包
    void decodeSplitFrame();           // 半包：分多次喂
    void rejectIllegalLength();
    void decodeEmptyBody();
};

// 头部字段是两端唯一必须逐字节一致的约定，所以直接按字节手解一遍
void TstProtocol::encodeHeaderIsBigEndian()
{
    const QByteArray raw = vp::encodeFrame(vp::C2S_HEARTBEAT, QJsonObject{{"t", 1}});
    const uchar *p = reinterpret_cast<const uchar *>(raw.constData());
    const quint32 len = (quint32(p[0]) << 24) | (quint32(p[1]) << 16)
                      | (quint32(p[2]) << 8)  |  quint32(p[3]);
    QCOMPARE(int(len), raw.size() - 4);          // len 不含自身 4 字节
    QCOMPARE(int((quint32(p[4]) << 8) | quint32(p[5])), int(vp::C2S_HEARTBEAT));
}

void TstProtocol::decodeSingleFrame()
{
    vp::FrameDecoder dec;
    const QList<vp::Frame> frames =
        dec.feed(vp::encodeFrame(vp::C2S_LOGIN, QJsonObject{{"phone", "13800000000"}}));
    QCOMPARE(frames.size(), 1);
    QCOMPARE(int(frames[0].cmd), int(vp::C2S_LOGIN));
    QCOMPARE(QJsonDocument::fromJson(frames[0].body).object().value("phone").toString(),
             QStringLiteral("13800000000"));
}

// TCP 是字节流，一次 readyRead 拿到两帧是常态，不能只解第一帧就返回
void TstProtocol::decodeTwoFramesInOneFeed()
{
    vp::FrameDecoder dec;
    QByteArray all = vp::encodeFrame(vp::C2S_HEARTBEAT, QJsonObject{{"t", 1}})
                   + vp::encodeFrame(vp::C2S_HEARTBEAT, QJsonObject{{"t", 2}});
    QCOMPARE(dec.feed(all).size(), 2);     // 一次喂两帧，必须都解出来
}

void TstProtocol::decodeSplitFrame()
{
    vp::FrameDecoder dec;
    const QByteArray raw = vp::encodeFrame(vp::C2S_LOGIN, QJsonObject{{"phone", "13800000000"}});
    QCOMPARE(dec.feed(raw.left(3)).size(), 0);        // 连头都没收全
    QCOMPARE(dec.feed(raw.mid(3, 4)).size(), 0);      // 头全了、body 没全
    auto rest = dec.feed(raw.mid(7));
    QCOMPARE(rest.size(), 1);                          // 补齐后一次性吐出
}

// len < 2 说明连 cmd 都装不下；超上限则是内存炸弹，两种都必须报错而不是继续等
void TstProtocol::rejectIllegalLength()
{
    vp::FrameDecoder dec;
    QByteArray bad("\x00\x00\x00\x01", 4);            // len=1 < 2，非法
    bad.append("\x00\x04", 2);
    QCOMPARE(dec.feed(bad).size(), 0);
    QVERIFY(dec.hasError());

    vp::FrameDecoder big;
    QByteArray huge("\x7F\xFF\xFF\xFF", 4);           // 远超上限
    huge.append("\x00\x04", 2);
    QCOMPARE(big.feed(huge).size(), 0);
    QVERIFY(big.hasError());
}

// 登出这类无参命令只有空对象，不能因为 body 为空就被当成半包丢掉
void TstProtocol::decodeEmptyBody()
{
    vp::FrameDecoder dec;
    auto frames = dec.feed(vp::encodeFrame(vp::C2S_LOGOUT, QJsonObject()));
    QCOMPARE(frames.size(), 1);
    QVERIFY(frames[0].body.isEmpty() || frames[0].body == QByteArray("{}"));
}

QTEST_MAIN(TstProtocol)
#include "tst_protocol.moc"
