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

#include "NativeFileSystem.h"
#include <windows.h>
#include "PreviewerEngineLog.h"

namespace {
std::wstring Utf8ToWide(const std::string& str)
{
    if (str.empty()) {
        return std::wstring();
    }
    int length = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), static_cast<int>(str.size()), nullptr, 0);
    if (length <= 0) {
        return std::wstring();
    }
    std::wstring result(static_cast<size_t>(length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, str.c_str(), static_cast<int>(str.size()), &result[0], length) <= 0) {
        return std::wstring();
    }
    return result;
}

std::string WideToUtf8(const std::wstring& str)
{
    if (str.empty()) {
        return std::string();
    }
    int length = WideCharToMultiByte(CP_UTF8, 0, str.c_str(), static_cast<int>(str.size()), nullptr, 0,
        nullptr, nullptr);
    if (length <= 0) {
        return std::string();
    }
    std::string result(static_cast<size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, str.c_str(), static_cast<int>(str.size()), &result[0], length,
                            nullptr, nullptr) <= 0) {
        return std::string();
    }
    return result;
}

class FindHandleGuard {
public:
    explicit FindHandleGuard(HANDLE handle) : handle(handle) {}
    ~FindHandleGuard()
    {
        if (handle != INVALID_HANDLE_VALUE) {
            FindClose(handle);
        }
    }
    FindHandleGuard(const FindHandleGuard&) = delete;
    FindHandleGuard& operator=(const FindHandleGuard&) = delete;
private:
    HANDLE handle;
};
}

namespace OHOS::Ide {
std::string NativeFileSystem::FindSubfolderByName(const std::string& parentFolderPath,
    const std::string& subfolderName)
{
    WIN32_FIND_DATAW datas;
    std::wstring path = Utf8ToWide(parentFolderPath);
    if (path.empty() && !parentFolderPath.empty()) {
        ELOG("failed to convert directory path:%s.", parentFolderPath.c_str());
        return "";
    }
    std::wstring searchPath = path + L"\\*";
    HANDLE handle = FindFirstFileW(searchPath.c_str(), &datas);
    if (handle == INVALID_HANDLE_VALUE) {
        ELOG("failed to open directory:%s.", parentFolderPath.c_str());
        return "";
    }
    FindHandleGuard guard(handle);
    do {
        if (datas.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            std::string dir = WideToUtf8(datas.cFileName);
            if (dir.empty()) {
                ELOG("failed to convert subfolder name.");
                continue;
            }
            if (dir.find(subfolderName) == 0) {
                std::string filePath = parentFolderPath + "\\" + dir;
                return filePath;
            }
        }
    } while (FindNextFileW(handle, &datas) != 0);
    return "";
}
}
