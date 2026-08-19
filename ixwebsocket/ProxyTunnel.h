#pragma once

#include "IXCancellationRequest.h"
#include "IXSocket.h"
#include <string>

namespace ix
{
    class ProxyTunnel
    {
    public:
        static int connect(const HttpProxyConfig* proxy_config,
                           const std::string& hostname,
                           int port,
                           std::string& errMsg,
                           const CancellationRequest& isCancellationRequested);
    };
} // namespace ix
