#include "ProxyTunnel.h"

#include "IXHttp.h"
#include "IXNetSystem.h"
#include "IXSelectInterrupt.h"
#include "IXSelectInterruptFactory.h"
#include "IXSocketConnect.h"
#include <algorithm>
#include <assert.h>
#include <fcntl.h>
#include <sstream>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#ifdef min
#undef min
#endif

namespace ix
{
    static const std::string base64_chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                            "abcdefghijklmnopqrstuvwxyz"
                                            "0123456789+/";

    static inline bool is_base64(unsigned char c)
    {
        return (isalnum(c) || (c == '+') || (c == '/'));
    }

    static std::string base64_encode(unsigned char const* bytes_to_encode, unsigned int in_len)
    {
        std::string ret;
        int i = 0;
        int j = 0;
        unsigned char char_array_3[3];
        unsigned char char_array_4[4];

        while (in_len--)
        {
            char_array_3[i++] = *(bytes_to_encode++);
            if (i == 3)
            {
                char_array_4[0] = (char_array_3[0] & 0xfc) >> 2;
                char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
                char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);
                char_array_4[3] = char_array_3[2] & 0x3f;

                for (i = 0; (i < 4); i++)
                    ret += base64_chars[char_array_4[i]];
                i = 0;
            }
        }

        if (i)
        {
            for (j = i; j < 3; j++)
                char_array_3[j] = '\0';

            char_array_4[0] = (char_array_3[0] & 0xfc) >> 2;
            char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
            char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);
            char_array_4[3] = char_array_3[2] & 0x3f;

            for (j = 0; (j < i + 1); j++)
                ret += base64_chars[char_array_4[j]];

            while ((i++ < 3))
                ret += '=';
        }

        return ret;
    }

    static inline std::string base64_encode(const char* str, unsigned int len)
    {
        return base64_encode((unsigned const char*) str, len);
    }

    ssize_t __send(int sockfd, char* buffer, size_t length)
    {
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif

        return ::send(sockfd, buffer, length, flags);
    }

    ssize_t __recv(int sockfd, void* buffer, size_t length)
    {
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif

        return ::recv(sockfd, (char*) buffer, length, flags);
    }

    static bool __writeBytes(int sockfd,
                             const std::string& str,
                             const CancellationRequest& isCancellationRequested)
    {
        int offset = 0;
        int len = (int) str.size();

        while (true)
        {
            if (isCancellationRequested && isCancellationRequested()) return false;

            ssize_t ret = __send(sockfd, (char*) &str[offset], len);

            // We wrote some bytes, as needed, all good.
            if (ret > 0)
            {
                if (ret == len)
                {
                    return true;
                }
                else
                {
                    offset += ret;
                    len -= ret;
                    continue;
                }
            }
            // There is possibly something to be writen, try again
            else if (ret < 0 && Socket::isWaitNeeded())
            {
                continue;
            }
            // There was an error during the write, abort
            else
            {
                return false;
            }
        }
    }


    PollResultType __poll(bool readyToRead,
                          int timeoutMs,
                          int sockfd,
                          const SelectInterruptPtr& selectInterrupt)
    {
        //
        // We used to use ::select to poll but on Android 9 we get large fds out of
        // ::connect which crash in FD_SET as they are larger than FD_SETSIZE. Switching
        // to ::poll does fix that.
        //
        // However poll isn't as portable as select and has bugs on Windows, so we
        // have a shim to fallback to select on those platforms. See
        // https://github.com/mpv-player/mpv/pull/5203/files for such a select wrapper.
        //
        nfds_t nfds = 1;
        struct pollfd fds[2];
        memset(fds, 0, sizeof(fds));

        fds[0].fd = sockfd;
        fds[0].events = (readyToRead) ? POLLIN : POLLOUT;

        // this is ignored by poll, but our select based poll wrapper on Windows needs it
        fds[0].events |= POLLERR;

        // File descriptor used to interrupt select when needed
        int interruptFd = -1;
        if (selectInterrupt)
        {
            interruptFd = selectInterrupt->getFd();

            if (interruptFd != -1)
            {
                nfds = 2;
                fds[1].fd = interruptFd;
                fds[1].events = POLLIN;
            }
        }

        int ret = ix::poll(fds, nfds, timeoutMs);

        PollResultType pollResult = PollResultType::ReadyForRead;
        if (ret < 0)
        {
            pollResult = PollResultType::Error;
        }
        else if (ret == 0)
        {
            pollResult = PollResultType::Timeout;
        }
        else if (interruptFd != -1 && fds[1].revents & POLLIN)
        {
            uint64_t value = selectInterrupt->read();

            if (value == Socket::kSendRequest)
            {
                pollResult = PollResultType::SendRequest;
            }
            else if (value == Socket::kCloseRequest)
            {
                pollResult = PollResultType::CloseRequest;
            }
        }
        else if (sockfd != -1 && readyToRead && fds[0].revents & POLLIN)
        {
            pollResult = PollResultType::ReadyForRead;
        }
        else if (sockfd != -1 && !readyToRead && fds[0].revents & POLLOUT)
        {
            pollResult = PollResultType::ReadyForWrite;

#ifdef _WIN32
            // On connect error, in async mode, windows will write to the exceptions fds
            if (fds[0].revents & POLLERR)
            {
                pollResult = PollResultType::Error;
            }
#else
            int optval = -1;
            socklen_t optlen = sizeof(optval);

            // getsockopt() puts the errno value for connect into optval so 0
            // means no-error.
            if (getsockopt(sockfd, SOL_SOCKET, SO_ERROR, &optval, &optlen) == -1 || optval != 0)
            {
                pollResult = PollResultType::Error;

                // set errno to optval so that external callers can have an
                // appropriate error description when calling strerror
                errno = optval;
            }
#endif
        }
        else if (sockfd != -1 && (fds[0].revents & POLLERR || fds[0].revents & POLLHUP ||
                                  fds[0].revents & POLLNVAL))
        {
            pollResult = PollResultType::Error;
        }

        return pollResult;
    }

    PollResultType __isReadyToRead(int sockfd, int timeoutMs)
    {
        if (sockfd == -1)
        {
            return PollResultType::Error;
        }

        bool readyToRead = true;
        SelectInterruptPtr _selectInterrupt;
        return __poll(readyToRead, timeoutMs, sockfd, _selectInterrupt);
    }

    bool __readByte(int sockfd, void* buffer, const CancellationRequest& isCancellationRequested)
    {
        while (true)
        {
            if (isCancellationRequested && isCancellationRequested()) return false;

            ssize_t ret;
            ret = __recv(sockfd, buffer, 1);

            // We read one byte, as needed, all good.
            if (ret == 1)
            {
                return true;
            }
            // There is possibly something to be read, try again
            else if (ret < 0 && Socket::isWaitNeeded())
            {
                // Wait with a 1ms timeout until the socket is ready to read.
                // This way we are not busy looping
                if (__isReadyToRead(sockfd, 1) == PollResultType::Error)
                {
                    return false;
                }
            }
            // There was an error during the read, abort
            else
            {
                return false;
            }
        }
    }

    std::pair<bool, std::string> __readLine(int sockfd,
                                            const CancellationRequest& isCancellationRequested)
    {
        char c;
        std::string line;
        line.reserve(64);

        for (int i = 0; i < 2 || (line[i - 2] != '\r' && line[i - 1] != '\n'); ++i)
        {
            if (!__readByte(sockfd, &c, isCancellationRequested))
            {
                // Return what we were able to read
                return std::make_pair(false, line);
            }

            line += c;
        }

        return std::make_pair(true, line);
    }

    static void closeSocket(int fd)
    {
#ifdef _WIN32
        closesocket(fd);
#else
        ::close(fd);
#endif
    }

    int ProxyTunnel::connect(const HttpProxyConfig* proxy_config,
                             const std::string& hostname,
                             int port,
                             std::string& errMsg,
                             const CancellationRequest& isCancellationRequested)
    {
        int sockfd = -1;
        bool proxy_enable =
            !!proxy_config && !proxy_config->host.empty() && proxy_config->port >= 0;
        if (!proxy_enable)
        {
            return SocketConnect::connect(hostname, port, errMsg, isCancellationRequested);
        }

        sockfd = SocketConnect::connect(
            proxy_config->host, proxy_config->port, errMsg, isCancellationRequested);

        if (sockfd <= 0) return sockfd;

        std::string proxyAuthHeader;
        if (!proxy_config->username.empty() && !proxy_config->password.empty())
        {
            proxyAuthHeader = proxy_config->username + ":" + proxy_config->password;
        }
        std::ostringstream req;
        req << "CONNECT " << hostname << ":" << port << " HTTP/1.1\r\n";
        req << "Host: " << hostname << "\r\n";
        if (!proxyAuthHeader.empty())
        {
            req << "Proxy-Authorization: Basic "
                << base64_encode(proxyAuthHeader.c_str(), proxyAuthHeader.size()) << "\r\n";
        }
        req << "Connection: keep-alive\r\n\r\n";

        std::string req_content = req.str();
        if (!__writeBytes(sockfd, req_content, isCancellationRequested))
        {
            closeSocket(sockfd);
            return -1;
        }

        auto resp = __readLine(sockfd, isCancellationRequested);
        auto respValid = resp.first;
        auto resp_text = resp.second;

        if (!respValid)
        {
            closeSocket(sockfd);
            return -1;
        }

        auto resp_status = Http::parseStatusLine(resp_text);

        if (resp_status.second != 200)
        {
            closeSocket(sockfd);
            return -1;
        }

        while (true)
        {
            auto line = __readLine(sockfd, isCancellationRequested);
            if (!line.first)
            {
                closeSocket(sockfd);
                return -1;
            }
            if (line.second.empty() || line.second == "\r\n")
            {
                break;
            }
        }

        return sockfd;
    }
}; // namespace ix