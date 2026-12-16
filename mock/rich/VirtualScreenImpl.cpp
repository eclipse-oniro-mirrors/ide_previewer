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

#include "VirtualScreenImpl.h"

#include <cinttypes>
#define boolean jpegboolean
#include "jpeglib.h"
#undef boolean

#include "CommandLineInterface.h"
#include "CommandParser.h"
#include "PreviewerEngineLog.h"
#include "TraceTool.h"
#include <sstream>

VirtualScreenImpl& VirtualScreenImpl::GetInstance()
{
    static VirtualScreenImpl virtualScreen;
    return virtualScreen;
}

void VirtualScreenImpl::SendBufferOnTimer()
{
    GetInstance().SetLoadDocFlag(VirtualScreen::LoadDocType::NORMAL);
    if (GetInstance().loadDocTempBuffer == nullptr) {
        PrintLoadDocFinishedLog("onRender timeout,no buffer to send");
        return;
    }
    VirtualScreen::isStartCount.store(true);
    {
        std::lock_guard<std::mutex> guard(WebSocketServer::GetInstance().mutex);
        if (GetInstance().loadDocCopyBuffer != nullptr) {
            delete [] GetInstance().loadDocCopyBuffer;
            GetInstance().loadDocCopyBuffer = nullptr;
        }
        GetInstance().loadDocCopyBuffer = new(std::nothrow) uint8_t[GetInstance().lengthTemp];
        if (!GetInstance().loadDocCopyBuffer) {
            ELOG("Memory allocation failed : loadDocCopyBuffer.");
            return;
        }
        std::copy(GetInstance().loadDocTempBuffer,
            GetInstance().loadDocTempBuffer + GetInstance().lengthTemp,
            GetInstance().loadDocCopyBuffer);
    }
    VirtualScreenImpl::GetInstance().protocolVersion =
        static_cast<uint16_t>(VirtualScreen::ProtocolVersion::LOADDOCRGBA);
    std::lock_guard<std::mutex> guard(GetInstance().bufferMutex);
    if (GetInstance().wholeBuffer != nullptr) {
        delete [] GetInstance().wholeBuffer;
        GetInstance().wholeBuffer = nullptr;
        GetInstance().screenBuffer = nullptr;
    }
    GetInstance().bufferSize = GetInstance().lengthTemp + GetInstance().headSize;
    GetInstance().wholeBuffer = new(std::nothrow) uint8_t[LWS_PRE + GetInstance().bufferSize];
    if (!GetInstance().wholeBuffer) {
        ELOG("Memory allocation failed : wholeBuffer.");
        return;
    }
    GetInstance().screenBuffer = GetInstance().wholeBuffer + LWS_PRE;
    GetInstance().SendPixmap(GetInstance().loadDocCopyBuffer, GetInstance().lengthTemp,
        GetInstance().widthTemp, GetInstance().heightTemp);
}

void VirtualScreenImpl::PrintLoadDocFinishedLog(const std::string& logStr)
{
    std::chrono::system_clock::time_point onRenderTimeNew;
    std::chrono::system_clock::time_point flushEmptyTimeNew;
    {
        std::lock_guard<std::mutex> guard(GetInstance().loadDocMutex);
        onRenderTimeNew = GetInstance().onRenderTime;
        flushEmptyTimeNew = GetInstance().flushEmptyTime;
    }
    ILOG("loadDoc: LoadDocFlag2:finished %s, onRenderTime:%" PRIu64 ", flushEmptyTime:%" PRIu64 ", \
        onRenderTimeStamp:%" PRIu64 " flushEmptyTimeStamp:%" PRIu64 "", logStr.c_str(),
        static_cast<uint64_t>(onRenderTimeNew.time_since_epoch().count()),
        static_cast<uint64_t>(flushEmptyTimeNew.time_since_epoch().count()),
        GetInstance().timeStampTemp.load(), GetInstance().flushEmptyTimeStamp.load());
}

bool VirtualScreenImpl::FlushEmptyFunc(std::chrono::system_clock::time_point endTime, int64_t timePassed)
{
    std::chrono::system_clock::time_point onRenderTimeNew;
    std::chrono::system_clock::time_point flushEmptyTimeNew;
    {
        std::lock_guard<std::mutex> guard(GetInstance().loadDocMutex);
        onRenderTimeNew = GetInstance().onRenderTime;
        flushEmptyTimeNew = GetInstance().flushEmptyTime;
    }
    if (onRenderTimeNew > flushEmptyTimeNew) {
        if (GetInstance().timeStampTemp.load() < GetInstance().flushEmptyTimeStamp.load()) {
            SendBufferOnTimer(); // 有收到结束标记，且flushEmpty后有继续出图
            PrintLoadDocFinishedLog("flushEmpty normal, onRender normal");
            return true;
        }
    } else {
        // flushEmpty后没有继续出图，计时100ms，如果仍没有onRender，发送上一次的的onRender buffer
        int64_t timePassed2 = std::chrono::duration_cast<std::chrono::milliseconds>(endTime -
            flushEmptyTimeNew).count();
        if (timePassed2 > TIMEOUT_ONRENDER_DURATION_MS) {
            if (GetInstance().timeStampTemp.load() < GetInstance().flushEmptyTimeStamp.load()) {
                SendBufferOnTimer();
                PrintLoadDocFinishedLog("flushEmpty normal, onRender timeout");
                return true;
            }
        }
    }
    if (timePassed >= TIMEOUT_NINE_S) { // 有结束点，无出图
        PrintLoadDocFinishedLog("flushEmpty normal, onRender timeout");
        return true; // 有收到结束标记，且超过最大时限还没有出图则结束
    }
    return false;
}

bool VirtualScreenImpl::NoFlushEmptyFunc(int64_t timePassed)
{
    std::chrono::system_clock::time_point onRenderTimeNew;
    {
        std::lock_guard<std::mutex> guard(GetInstance().loadDocMutex);
        onRenderTimeNew = GetInstance().onRenderTime;
    }
    if (timePassed >= SEND_IMG_DURATION_MS &&
        onRenderTimeNew != std::chrono::system_clock::time_point::min()) {
        SendBufferOnTimer(); // 没有收到结束标记，300ms内有出图选取最后一张图
        PrintLoadDocFinishedLog("async load, flushEmpty timeout, onRender normal");
        return true;
    }
    if (timePassed >= TIMEOUT_NINE_S) {
        SendBufferOnTimer();
        PrintLoadDocFinishedLog("flushEmpty timeout, onRender unknown");
        return true; // 没有收到结束标记，且超过最大时限还没有出图则结束
    }
    return false;
}


void VirtualScreenImpl::StartTimer()
{
    while (true) {
        auto endTime = std::chrono::system_clock::now();
        std::chrono::system_clock::time_point startTime;
        {
            std::lock_guard<std::mutex> guard(VirtualScreen::timeMutex);
            startTime = VirtualScreenImpl::GetInstance().startTime;
        }
        int64_t timePassed = std::chrono::duration_cast<std::chrono::milliseconds>(endTime -
                                startTime).count();
        bool ret = false;
        if (GetInstance().isFlushEmpty.load()) {
            ret = FlushEmptyFunc(endTime, timePassed);
        } else {
            ret = NoFlushEmptyFunc(timePassed);
        }
        if (ret) {
            return;
        }
    }
}

bool VirtualScreenImpl::LoadDocCallback(const void* data, const size_t length, const int32_t width,
                                        const int32_t height, const uint64_t timeStamp)
{
    ILOG("LoadDocCallback start.");
    constexpr size_t maxLoadDocLength = 100 * 1024 * 1024; //100MB
    if (data == nullptr || length == 0 || length > maxLoadDocLength) {
        ELOG("LoadDocCallback invalid input: data is null or length is 0.");
        return false;
    }
    if (timeStamp < GetInstance().loadDocTimeStamp.load()) {
        return false;
    }
    if (GetInstance().GetLoadDocFlag() == VirtualScreen::LoadDocType::FINISHED) {
        {
            std::lock_guard<std::mutex> guard(WebSocketServer::GetInstance().mutex);
            if (GetInstance().GetLoadDocFlag() != VirtualScreen::LoadDocType::FINISHED) {
                return true;
            }
            if (GetInstance().loadDocTempBuffer != nullptr) {
                delete [] GetInstance().loadDocTempBuffer;
                GetInstance().loadDocTempBuffer = nullptr;
            }
            GetInstance().lengthTemp = length;
            GetInstance().widthTemp = width;
            GetInstance().heightTemp = height;
            GetInstance().timeStampTemp.store(timeStamp);
            GetInstance().loadDocTempBuffer = new(std::nothrow) uint8_t[length];
            if (!GetInstance().loadDocTempBuffer) {
                ELOG("Memory allocation failed : loadDocTempBuffer.");
                return false;
            }
            const uint8_t* dataPtr = reinterpret_cast<const uint8_t*>(data);
            std::copy(dataPtr, dataPtr + length, GetInstance().loadDocTempBuffer);
            {
                std::lock_guard<std::mutex> timeGuard(GetInstance().loadDocMutex);
                GetInstance().onRenderTime = std::chrono::system_clock::now();
            }
        }
        if (VirtualScreen::isStartCount.exchange(false)) {
            {
                std::lock_guard<std::mutex> timeGuard(VirtualScreen::timeMutex);
                VirtualScreen::startTime = std::chrono::system_clock::now();
            }
            std::thread timerThread(std::ref(VirtualScreenImpl::StartTimer));
            timerThread.detach();
        }
        return false;
    }
    return true;
}

bool VirtualScreenImpl::Callback(const void* data, const size_t length,
                                 const int32_t width, const int32_t height, const uint64_t timeStamp)
{
    if (VirtualScreenImpl::GetInstance().StopSendStaticCardImage(STOP_SEND_CARD_DURATION_MS)) {
        return false; // 静态卡片
    }
    if (VirtualScreenImpl::GetInstance().GetLoadDocFlag() < VirtualScreen::LoadDocType::FINISHED) {
        return false;
    }
    if (VirtualScreenImpl::GetInstance().JudgeAndDropFrame()) {
        return false; // 丢帧*
    }
    bool staticRet = VirtualScreen::JudgeStaticImage(SEND_IMG_DURATION_MS);
    if (!staticRet) {
        return false; // 平行世界
    }
    if (!LoadDocCallback(data, length, width, height, timeStamp)) {
        return false; // 组件预览
    }

    std::lock_guard<std::mutex> guard(GetInstance().bufferMutex);
    if (GetInstance().wholeBuffer != nullptr) {
        delete [] GetInstance().wholeBuffer;
        GetInstance().wholeBuffer = nullptr;
        GetInstance().screenBuffer = nullptr;
    }
    GetInstance().bufferSize = length + GetInstance().headSize;
    GetInstance().wholeBuffer = new(std::nothrow) uint8_t[LWS_PRE + GetInstance().bufferSize];
    if (!GetInstance().wholeBuffer) {
        ELOG("Memory allocation failed : wholeBuffer.");
        return false;
    }
    GetInstance().screenBuffer = GetInstance().wholeBuffer + LWS_PRE;

    return GetInstance().SendPixmap(data, length, width, height);
}

bool VirtualScreenImpl::FlushEmptyCallback(const uint64_t timeStamp)
{
    if (timeStamp < GetInstance().loadDocTimeStamp.load()) {
        return false;
    }
    ILOG("loadDoc: flushEmptyTimeStamp:%" PRIu64 ", loadDocTimeStamp:%" PRIu64 "",
        timeStamp, GetInstance().loadDocTimeStamp.load());
    GetInstance().isFlushEmpty.store(true);
    {
        std::lock_guard<std::mutex> guard(GetInstance().loadDocMutex);
        GetInstance().flushEmptyTime = std::chrono::system_clock::now();
    }
    GetInstance().flushEmptyTimeStamp.store(timeStamp);
    return true;
}

void VirtualScreenImpl::InitFlushEmptyTime()
{
    GetInstance().isFlushEmpty.store(false);
    {
        std::lock_guard<std::mutex> guard(GetInstance().loadDocMutex);
        GetInstance().flushEmptyTime = std::chrono::system_clock::time_point::min();
        GetInstance().onRenderTime = std::chrono::system_clock::time_point::min();
    }
    GetInstance().flushEmptyTimeStamp.store(0);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    GetInstance().loadDocTimeStamp.store(ts.tv_sec * secToNanosec + ts.tv_nsec);
    ILOG("loadDoc: loadDocTimeStamp:%" PRIu64 "", GetInstance().loadDocTimeStamp.load());
}

bool VirtualScreenImpl::PageCallback(const std::string currentRouterPath)
{
    std::string currentRouter = currentRouterPath.substr(0, currentRouterPath.size() - 3);
    ILOG("PageCallback currentPage is : %s", currentRouter.c_str());
    GetInstance().SetCurrentRouter(currentRouter);
    Json2::Value val;
    CommandLineInterface::GetInstance().CreatCommandToSendData("CurrentRouter", val, "get");
    return true;
}

bool VirtualScreenImpl::LoadContentCallback(const std::string currentRouterPath)
{
    ILOG("LoadContentCallback currentPage is : %s", currentRouterPath.c_str());
    GetInstance().SetAbilityCurrentRouter(currentRouterPath);
    Json2::Value val;
    CommandLineInterface::GetInstance().CreatCommandToSendData("LoadContent", val, "get");
    return true;
}

void VirtualScreenImpl::FastPreviewCallback(const std::string& jsonStr)
{
    GetInstance().SetFastPreviewMsg(jsonStr);
    Json2::Value val;
    CommandLineInterface::GetInstance().CreatCommandToSendData("FastPreviewMsg", val, "get");
}

void VirtualScreenImpl::InitAll(std::string pipeName, std::string pipePort)
{
    VirtualScreen::InitPipe(pipeName, pipePort);
}

VirtualScreenImpl::VirtualScreenImpl()
    : isFirstSend(true),
      isFirstRender(true),
      writed(0),
      wholeBuffer(nullptr),
      screenBuffer(nullptr),
      bufferSize(0),
      currentPos(0)
{
}

VirtualScreenImpl::~VirtualScreenImpl()
{
    std::lock_guard<std::mutex> guard(bufferMutex);
    FreeJpgMemory();
    if (WebSocketServer::GetInstance().firstImageBuffer) {
        delete [] WebSocketServer::GetInstance().firstImageBuffer;
        WebSocketServer::GetInstance().firstImageBuffer = nullptr;
    }
    if (VirtualScreenImpl::GetInstance().loadDocTempBuffer != nullptr) {
        delete [] VirtualScreenImpl::GetInstance().loadDocTempBuffer;
        VirtualScreenImpl::GetInstance().loadDocTempBuffer = nullptr;
    }
    if (VirtualScreenImpl::GetInstance().loadDocCopyBuffer != nullptr) {
        delete [] VirtualScreenImpl::GetInstance().loadDocCopyBuffer;
        VirtualScreenImpl::GetInstance().loadDocCopyBuffer = nullptr;
    }
}

void VirtualScreenImpl::Send(const void* data, int32_t retWidth, int32_t retHeight)
{
    if (CommandParser::GetInstance().GetScreenMode() == CommandParser::ScreenMode::STATIC
        && VirtualScreen::isOutOfSeconds) {
        return;
    }

    if (retWidth < 1 || retHeight < 1) {
        FLOG("VirtualScreenImpl::Send the retWidth or height is invalid value");
        return;
    }
    if (screenBuffer == nullptr || data == nullptr) {
        ELOG("VirtualScreenImpl::Send buffer is null");
        return;
    }
    unsigned char* dataTemp = new(std::nothrow) unsigned char[retWidth * retHeight * jpgPix];
    if (!dataTemp) {
        ELOG("Memory allocation failed : dataTemp.");
        return;
    }
    for (int i = 0; i < retHeight; i++) {
        for (int j = 0; j < retWidth; j++) {
            int inputBasePos = i * retWidth * pixelSize + j * pixelSize;
            int nowBasePos = i * retWidth * jpgPix + j * jpgPix;
            dataTemp[nowBasePos + redPos] = *((char*)data + inputBasePos + redPos);
            dataTemp[nowBasePos + greenPos] = *((char*)data + inputBasePos + greenPos);
            dataTemp[nowBasePos + bluePos] = *((char*)data + inputBasePos + bluePos);
        }
    }
    VirtualScreen::RgbToJpg(dataTemp, retWidth, retHeight);
    delete [] dataTemp;
    if (jpgBufferSize > bufferSize - headSize) {
        FLOG("VirtualScreenImpl::Send length must < %d", bufferSize - headSize);
        return;
    }

    std::copy(jpgScreenBuffer, jpgScreenBuffer + jpgBufferSize, screenBuffer + headSize);
    writed = WebSocketServer::GetInstance().WriteData(screenBuffer, headSize + jpgBufferSize);
    BackupAndDeleteBuffer(jpgBufferSize);
}

void VirtualScreenImpl::SendRgba(const void* data, size_t length)
{
    if (screenBuffer == nullptr || data == nullptr || headSize + length > bufferSize) {
        ELOG("VirtualScreenImpl::SendRgba buffer is null or length is invalid.");
        return;
    }
    const char* charData = reinterpret_cast<const char*>(data);
    std::copy(charData, charData + length, screenBuffer + headSize);
    writed = WebSocketServer::GetInstance().WriteData(screenBuffer, headSize + length);
    BackupAndDeleteBuffer(length);
}

void VirtualScreenImpl::BackupAndDeleteBuffer(const unsigned long imageBufferSize)
{
    std::lock_guard<std::mutex> guard(WebSocketServer::GetInstance().mutex);
    if (WebSocketServer::GetInstance().firstImageBuffer) {
        delete [] WebSocketServer::GetInstance().firstImageBuffer;
        WebSocketServer::GetInstance().firstImageBuffer = nullptr;
    }
    WebSocketServer::GetInstance().firstImageBuffer = new(std::nothrow) uint8_t[LWS_PRE + bufferSize];
    if (!WebSocketServer::GetInstance().firstImageBuffer) {
        ELOG("Memory allocation failed : firstImageBuffer.");
        return;
    }
    WebSocketServer::GetInstance().firstImagebufferSize = headSize + jpgBufferSize;
    std::copy(screenBuffer,
              screenBuffer + headSize + imageBufferSize,
              WebSocketServer::GetInstance().firstImageBuffer + LWS_PRE);

    FreeJpgMemory();
}

bool VirtualScreenImpl::JudgeBeforeSend(const void* data)
{
    if (data == nullptr) {
        ELOG("render callback data is null.");
        invalidFrameCountPerMinute++;
        return false;
    }
    if (!isWebSocketConfiged) {
        ELOG("image socket is not ready");
        return false;
    }
    return true;
}

bool VirtualScreenImpl::SendPixmap(const void* data, size_t length, int32_t retWidth, int32_t retHeight)
{
    if (!JudgeBeforeSend(data)) {
        return false;
    }
    if (isFirstRender) {
        ILOG("Get first render buffer");
        TraceTool::GetInstance().HandleTrace("Get first render buffer");
        isFirstRender = false;
    }
    isFrameUpdated = true;
    currentPos = 0;
    WriteBuffer(headStart);
    WriteBuffer(retWidth);
    WriteBuffer(retHeight);
    WriteBuffer(retWidth);
    WriteBuffer(retHeight);
    if (!CommandParser::GetInstance().IsRegionRefresh()) {
        for (size_t i = 0; i < headReservedSize / sizeof(int32_t); i++) {
            WriteBuffer(static_cast<uint32_t>(0));
        }
    } else {
        uint16_t x1 = 0;
        uint16_t y1 = 0;
        uint16_t width = static_cast<uint16_t>(retWidth);
        uint16_t height = static_cast<uint16_t>(retHeight);
        WriteBuffer(protocolVersion);
        WriteBuffer(x1);
        WriteBuffer(y1);
        WriteBuffer(width);
        WriteBuffer(height);
        for (size_t i = 0; i < 10 / sizeof(uint16_t); i++) { // fill 10bytes for header
            WriteBuffer(static_cast<uint16_t>(0));
        }
    }
    if (CommandParser::GetInstance().IsComponentMode()) {
        SendRgba(data, length);
    } else {
        Send(data, retWidth, retHeight);
    }
    if (isFirstSend) {
        ILOG("Send first buffer finish");
        TraceTool::GetInstance().HandleTrace("Send first buffer finish");
        isFirstSend = false;
    }
    validFrameCountPerMinute++;
    sendFrameCountPerMinute++;
    return writed >= 0 && static_cast<size_t>(writed) == length;
}

void VirtualScreenImpl::FreeJpgMemory()
{
    if (wholeBuffer != nullptr) {
        delete [] wholeBuffer;
        wholeBuffer = nullptr;
        screenBuffer = nullptr;
    }
    if (jpgScreenBuffer != nullptr) {
        free(jpgScreenBuffer);
        jpgScreenBuffer = NULL;
        jpgBufferSize = 0;
    }
    if (loadDocCopyBuffer != nullptr) {
        delete [] loadDocCopyBuffer;
        loadDocCopyBuffer = nullptr;
    }
    if (loadDocTempBuffer != nullptr) {
        delete [] loadDocTempBuffer;
        loadDocTempBuffer = nullptr;
    }
}

ScreenInfo VirtualScreenImpl::GetScreenInfo()
{
    ScreenInfo info;
    info.orignalResolutionWidth = GetOrignalWidth();
    info.orignalResolutionHeight = GetOrignalHeight();
    info.compressionResolutionWidth = GetCompressionWidth();
    info.compressionResolutionHeight = GetCompressionHeight();
    info.foldStatus = GetFoldStatus();
    info.foldable = GetFoldable();
    info.foldWidth = GetFoldWidth();
    info.foldHeight = GetFoldHeight();
    return info;
}

void VirtualScreenImpl::InitFoldParams()
{
    CommandParser& parser = CommandParser::GetInstance();
    FoldInfo info;
    parser.GetFoldInfo(info);
    if (parser.IsSet("foldable")) {
        SetFoldable(info.foldable);
    }
    if (parser.IsSet("foldStatus")) {
        SetFoldStatus(info.foldStatus);
    }
    if (parser.IsSet("fr")) {
        SetFoldResolution(info.foldResolutionWidth, info.foldResolutionHeight);
    }
}
