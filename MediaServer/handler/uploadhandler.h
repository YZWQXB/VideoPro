#ifndef VPSERVER_UPLOADHANDLER_H
#define VPSERVER_UPLOADHANDLER_H

#include "protocol.h"

class ClientSession;

namespace uploadhandler {

/// 新建/续传任务：返回 uploadId、总分片数、已完成分片数
void handleInit(const vp::Frame &frame, ClientSession *session);

/// 收一片。body 是「JSON 头 \n 二进制」，不是纯 JSON
void handleChunk(const vp::Frame &frame, ClientSession *session);

/// 收尾：校验完整性、按序合并、写 video 表、触发转码
void handleFinish(const vp::Frame &frame, ClientSession *session);

/// 定时把内存里的上传进度刷回 upload_task（main 里 200ms 定时调用）
void flushUploadStates();

} // namespace uploadhandler

#endif // VPSERVER_UPLOADHANDLER_H
