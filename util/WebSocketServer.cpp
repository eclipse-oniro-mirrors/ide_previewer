/*
 * Copyright (c) 2023 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <atomic>
#include <thread>
#include "securec.h"
#include "CommandLineInterface.h"
#include "PreviewerEngineLog.h"
#include "WebSocketServer.h"

std::atomic<lws*> WebSocketServer::webSocket{nullptr};
std::atomic<bool> WebSocketServer::interrupted = false;
std::atomic<WebSocketServer::WebSocketState> WebSocketServer::webSocketWritable{WebSocketState::INIT};
uint8_t* WebSocketServer::firstImageBuffer = nullptr;
uint64_t WebSocketServer::firstImagebufferSize = 0;

WebSocketServer::WebSocketServer() : serverThread(nullptr), serverPort(0)
{
    protocols[0] = {"ws", WebSocketServer::ProtocolCallback, 0, MAX_PAYLOAD_SIZE};
    protocols[1] = {NULL, NULL, 0, 0};
}

WebSocketServer::~WebSocketServer() {}

WebSocketServer& WebSocketServer::GetInstance()
{
    static WebSocketServer server;
    return server;
}

void WebSocketServer::SetServerPort(int port)
{
    serverPort = port;
}

void WebSocketServer::SetSid(const std::string curSid)
{
    sid = curSid;
}

bool WebSocketServer::CheckSid(struct lws* wsi)
{
    if (WebSocketServer::GetInstance().sid.empty()) {
        return true;
    }
    std::string uri(WebSocketServer::sidMaxLength, '\0');
    int uriLength = lws_hdr_copy(wsi, &uri[0], uri.size(), WSI_TOKEN_GET_URI);
    if (uriLength <= 0) {
        return false;
    }
    uri.resize(uriLength);
    if (uri.empty()) {
        return false;
    }
    const std::string::size_type start = uri.find_last_of('/');
    if (start == std::string::npos) {
        return false;
    }
    std::string curSid = uri.substr(start + 1); // add 1 to next index
    if (curSid == WebSocketServer::GetInstance().sid) {
        ILOG("Websocket path validation passed.");
        return true;
    } else {
        ELOG("Websocket path validation failed.");
        return false;
    }
}

int WebSocketServer::ProtocolCallback(struct lws* wsi, enum lws_callback_reasons reason,
    void* user, void* in, size_t len)
{
    switch (reason) {
        case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION:
            if (!CheckSid(wsi)) {
                return 1; // 1 is connection denied
            }
            break;
        case LWS_CALLBACK_PROTOCOL_INIT:
            ILOG("Engine Websocket protocol init");
            break;
        case LWS_CALLBACK_ESTABLISHED:
            ILOG("Websocket client connect");
            webSocket.store(wsi);
            lws_callback_on_writable(wsi);
            break;
        case LWS_CALLBACK_RECEIVE:
            break;
        case LWS_CALLBACK_SERVER_WRITEABLE:
            ILOG("Engine websocket server writeable");
            {
                std::lock_guard<std::mutex> guard(WebSocketServer::GetInstance().mutex);
                if (firstImagebufferSize > 0 && webSocketWritable.load() == WebSocketState::UNWRITEABLE &&
                    firstImageBuffer != nullptr) {
                    ILOG("Send last image after websocket reconnected");
                    lws_write(wsi,
                        firstImageBuffer + LWS_PRE,
                        firstImagebufferSize,
                        LWS_WRITE_BINARY);
                }
            }
            webSocketWritable.store(WebSocketState::WRITEABLE);
            break;
        case LWS_CALLBACK_CLOSED:
            ILOG("Websocket client connection closed");
            webSocketWritable.store(WebSocketState::UNWRITEABLE);
            webSocket.store(nullptr);
            break;
        default:
            break;
    }
    return 0;
}

void WebSocketServer::SignalHandler(int sig)
{
    interrupted = true;
}

void WebSocketServer::StartWebsocketListening()
{
    const auto sig = signal(SIGINT, SignalHandler);
    if (sig == SIG_ERR) {
        ELOG("StartWebsocketListening failed");
        return;
    }
    ILOG("Begin to start websocket listening!");
    struct lws_context_creation_info contextInfo = {0};
    contextInfo.port = serverPort;
    contextInfo.iface = serverHostname;
    contextInfo.protocols = protocols;
    contextInfo.ip_limit_wsi = websocketMaxConn;
    contextInfo.options  = LWS_SERVER_OPTION_VALIDATE_UTF8;
    struct lws_context* context = lws_create_context(&contextInfo);
    if (context == nullptr) {
        ELOG("WebSocketServer::StartWebsocketListening context memory allocation failed");
        return;
    }
    while (!interrupted) {
        if (lws_service(context, WEBSOCKET_SERVER_TIMEOUT)) {
            interrupted = true;
        }
    }
    lws_context_destroy(context);
}

void WebSocketServer::Run()
{
    serverThread = std::make_unique<std::thread>([this]() {
        this->StartWebsocketListening();
    });
    if (serverThread == nullptr) {
        ELOG("WebSocketServer::Start serverThread memory allocation failed");
        return;
    }
    serverThread->detach();
}

int WebSocketServer::WriteChunk(unsigned char* data, size_t offset, size_t toWrite, bool isLastFrame)
{
    lws* webSocketHandle = webSocket.load();
    if (webSocketHandle == nullptr) {
        ELOG("WriteChunk called with null webSocket.");
        return -1;
    }
    size_t totalBufSize = LWS_PRE + toWrite;
    unsigned char* sendBuf = (unsigned char*)malloc(totalBufSize);
    if (!sendBuf) {
        ELOG("Failed to allocate send buffer for chunk at offset %zu.", offset);
        return -1;
    }
    if (EOK != memset_s(sendBuf, totalBufSize, 0, totalBufSize)) {
        free(sendBuf);
        ELOG("sendBuf memset_s failed.");
        return -1;
    }
    if (EOK != memcpy_s(sendBuf + LWS_PRE, totalBufSize - LWS_PRE, data + offset, toWrite)) {
        free(sendBuf);
        ELOG("sendBuf memcpy_s failed.");
        return -1;
    }

    enum lws_write_protocol flags;
    if (offset == 0) {
        flags = isLastFrame ? LWS_WRITE_BINARY : (enum lws_write_protocol)(LWS_WRITE_BINARY | LWS_WRITE_NO_FIN);
    } else {
        flags = isLastFrame ? LWS_WRITE_CONTINUATION :
            (enum lws_write_protocol)(LWS_WRITE_CONTINUATION | LWS_WRITE_NO_FIN);
    }
    int ret = lws_write(webSocketHandle, sendBuf + LWS_PRE, toWrite, flags);
    free(sendBuf);

    if (ret < 0) {
        ELOG("lws_write failed at offset %zu, error = %s", offset, strerror(errno));
        return -1;
    }
    if (ret == 0) {
        WLOG("lws_write busy at offset %zu, will retry", offset);
        return 0;
    }
    if (static_cast<size_t>(ret) != toWrite) {
        WLOG("lws_write partial send at offset %zu, sent = %d,expected = %zu", offset, ret, toWrite);
    }
    return ret;
}

size_t WebSocketServer::WriteData(unsigned char* data, size_t length)
{
    while (webSocketWritable.load() != WebSocketState::WRITEABLE) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (webSocket.load() == nullptr || webSocketWritable.load() != WebSocketState::WRITEABLE) {
        return 0;
    }
    size_t written = 0;
    const size_t chunkSize = MAX_PAYLOAD_SIZE;
    while (written < length) {
        size_t remaining = length - written;
        size_t toWrite = (remaining < chunkSize) ? remaining : chunkSize;
        bool isLastFrame = (written + toWrite >= length);

        int sendRet = WriteChunk(data, written, toWrite, isLastFrame);
        if (sendRet < 0) {
            ELOG("WriteChunk fatal error at written = %zu", written);
            break;
        } else if (sendRet == 0) {
            webSocketWritable.store(WebSocketState::UNWRITEABLE);
            lws* webSocketHandle = webSocket.load();
            if (webSocketHandle != nullptr) {
                lws_callback_on_writable(webSocketHandle);
            }
            while (webSocket.load() != nullptr && webSocketWritable.load() != WebSocketState::WRITEABLE) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (webSocket.load() == nullptr) {
                ELOG("webSocket disconnected while waiting for writable");
                break;
            }
            continue;
        } else {
            written += sendRet;
            if (written < length) {
                const int timeOut = 30;
                std::this_thread::sleep_for(std::chrono::milliseconds(timeOut));
            }
        }
    }
    ILOG("lws_write fragmented:total = %zu, written = %zu", length, written);
    return written;
}
