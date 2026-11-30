#include "messages.hpp"

namespace nn::client {

std::wstring ConnectErrorText(ConnectError error, const std::wstring& host, const std::wstring& detail) {
    switch (error) {
        case ConnectError::kNone:
            return std::wstring();
        case ConnectError::kEmptyHost:
            return L"请输入主机地址";
        case ConnectError::kResolveFailed:
            return L"无法解析主机地址 " + host;
        case ConnectError::kConnectFailed:
            return L"无法连接到 " + host + L"，请确认主机已运行 nnStream Host、地址正确、端口 48990 已放行 [" + detail +
                   L"]";
        case ConnectError::kHandshakeTimeout:
            // A host that is already serving another client accepts the TCP connection but never
            // answers the hello, so from here it is indistinguishable from a silent host.
            return L"连接 " + host +
                   L" 超时：主机没有响应。请确认该地址运行着 nnStream Host；主机正被另一个客户端使用时也会出现此提示";
        case ConnectError::kVersionMismatch:
            return L"协议版本不匹配，请把主机和客户端更新到同一版本";
        case ConnectError::kClosedByHost:
            return L"主机已关闭连接";
        case ConnectError::kTcpMediaUnsupported:
            return L"主机版本不支持 TCP 媒体模式，请更新主机（重新构建安装）后再试";
    }
    return std::wstring();
}

} // namespace nn::client
