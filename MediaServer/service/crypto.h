#ifndef VPSERVER_CRYPTO_H
#define VPSERVER_CRYPTO_H

#include <QString>

/**
 * @brief 口令相关工具
 *
 * 约定（两端必须一致）：
 *   客户端传输的 authKey = SHA-256( phone + ":" + password ) 的 hex（64 字符）
 *   服务端落库        pwd_hash = PBKDF2-HMAC-SHA256(authKey, 随机盐, 10000 次, 32 字节) 的 hex
 *
 * 这样明文密码既不上网，也不落库；即使库被拖走，也要再跑一遍 PBKDF2 才能还原 authKey。
 */
namespace crypto {

/// 生成 n 字节随机数的 hex 表示（2n 个字符），用于盐
QString randomHex(int bytes);

QString sha256Hex(const QByteArray &data);

/// authKey + 盐 → PBKDF2 摘要（hex）
QString pbkdf2Hex(const QString &authKey, const QString &saltHex, int iterations = 10000);

/// 定长比较，避免 == 提前返回造成的时序差异
bool safeEquals(const QString &lhs, const QString &rhs);

} // namespace crypto

#endif // VPSERVER_CRYPTO_H
