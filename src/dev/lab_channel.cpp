// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#include "dev/lab_channel.h"

#include "log.h"

#include <windows.h>
#include <sddl.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace dev
{
    namespace
    {
        bool OnlyThisUser(SECURITY_ATTRIBUTES& sa, PSECURITY_DESCRIPTOR& sd)
        {
            HANDLE token = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
                return false;
            DWORD size = 0;
            GetTokenInformation(token, TokenUser, nullptr, 0, &size);
            std::vector<BYTE> buffer(size);
            bool ok = size && GetTokenInformation(token, TokenUser, buffer.data(), size, &size);
            CloseHandle(token);
            LPWSTR sid = nullptr;
            if (!ok || !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &sid))
                return false;
            std::wstring sddl = L"D:P(A;;GA;;;" + std::wstring(sid) + L")";
            LocalFree(sid);
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr))
                return false;
            sa = {sizeof(sa), sd, FALSE};
            return true;
        }

        std::atomic<LabChannel*> g_watcher{nullptr};

        bool HasControlCharacters(const std::string& line)
        {
            for (unsigned char c : line)
                if (c < 0x20 || c == 0x7F)
                    return true;
            return false;
        }
    }

    LabChannel::~LabChannel()
    {
        Stop();
    }

    bool LabChannel::Start(const std::wstring& pipeName)
    {
        if (Running())
            return false;
        SECURITY_ATTRIBUTES sa{};
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!OnlyThisUser(sa, sd))
        {
            LOG_ERROR("Lab channel: couldn't limit it to this user (error %lu); not opened", GetLastError());
            return false;
        }
        HANDLE pipe = CreateNamedPipeW(pipeName.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, &sa);
        LocalFree(sd);
        if (pipe == INVALID_HANDLE_VALUE)
        {
            LOG_ERROR("Lab channel: couldn't open it (error %lu)", GetLastError());
            return false;
        }
        m_pipe = pipe;
        m_ioEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        m_stopping = false;
        m_hasCommand = m_hasReply = false;
        {
            std::lock_guard lock(m_watchMutex);
            m_watchStop = false;
        }
        LabChannel* none = nullptr;
        if (g_watcher.compare_exchange_strong(none, this))
            Log::SetLineHook(&LabChannel::OnLogLine);
        Watch(true);
        m_thread = std::thread(&LabChannel::Run, this);
        return true;
    }

    void LabChannel::Stop()
    {
        if (!Running())
            return;
        {
            std::lock_guard lock(m_mutex);
            m_stopping = true;
        }
        m_answered.notify_all();
        {
            std::lock_guard lock(m_watchMutex);
            m_watchStop = true;
        }
        m_logged.notify_all();
        SetEvent(m_stopEvent);
        m_thread.join();
        Watch(false);
        LabChannel* self = this;
        if (g_watcher.compare_exchange_strong(self, nullptr))
            Log::SetLineHook(nullptr);
        CloseHandle(m_pipe);
        CloseHandle(m_ioEvent);
        CloseHandle(m_stopEvent);
        m_pipe = m_ioEvent = m_stopEvent = nullptr;
        m_hasCommand = m_hasReply = false;
    }

    bool LabChannel::TakeCommand(uint32_t& id, std::string& line)
    {
        std::lock_guard lock(m_mutex);
        if (!m_hasCommand)
            return false;
        m_hasCommand = false;
        id = m_commandId;
        line = std::move(m_command);
        return true;
    }

    void LabChannel::Reply(uint32_t id, std::string text)
    {
        std::string oneLine;
        for (char c : text)
        {
            if (c == '\n')
                oneLine += " | ";
            else if (c != '\r')
                oneLine += c;
        }
        {
            std::lock_guard lock(m_mutex);
            m_hasReply = true;
            m_replyId = id;
            m_reply = std::move(oneLine);
        }
        m_answered.notify_all();
    }

    std::string LabChannel::Ask(const std::string& line)
    {
        std::unique_lock lock(m_mutex);
        uint32_t id = m_nextId++;
        m_commandId = id;
        m_command = line;
        m_hasCommand = true;
        m_hasReply = false;
        bool answered = m_answered.wait_for(lock, std::chrono::milliseconds(kLabReplyWaitMs),
            [&] { return m_stopping || (m_hasReply && m_replyId == id); });
        if (m_stopping)
            return "stopping";
        if (!answered)
        {
            m_hasCommand = false;
            return "timeout: the game didn't take it (loading, or not running its frames?)";
        }
        m_hasReply = false;
        return std::move(m_reply);
    }

    void LabChannel::OnLogLine(const char* message)
    {
        LabChannel* lab = g_watcher;
        if (!lab || std::strncmp(message, "Lab: ", 5) == 0)
            return;
        {
            std::lock_guard lock(lab->m_watchMutex);
            if (!lab->m_watching)
                return;
            if (lab->m_lines.size() >= kMaxWatchedLines)
                lab->m_lines.erase(lab->m_lines.begin(), lab->m_lines.begin() + kMaxWatchedLines / 2);
            lab->m_lines.emplace_back(message);
        }
        lab->m_logged.notify_all();
    }

    void LabChannel::Watch(bool on)
    {
        std::lock_guard lock(m_watchMutex);
        m_watching = on;
        m_lines.clear();
    }

    std::string LabChannel::WaitFor(const std::string& line)
    {
        const char* p = line.c_str() + 8;
        while (*p == ' ')
            ++p;
        std::string text;
        if (*p == '"')
        {
            const char* end = std::strchr(p + 1, '"');
            if (!end)
                return "waitfor \"<text>\" <timeout ms>: no closing quote";
            text.assign(p + 1, end);
            p = end + 1;
        }
        else
        {
            const char* end = std::strchr(p, ' ');
            text.assign(p, end ? end : p + std::strlen(p));
            p += text.size();
        }
        while (*p == ' ')
            ++p;
        char* rest = nullptr;
        unsigned long timeout = *p ? std::strtoul(p, &rest, 10) : kLabReplyWaitMs;
        if (text.empty() || (*p && (*rest || !timeout)))
            return "waitfor \"<text>\" <timeout ms>: no text, or the timeout isn't a number";
        if (timeout > kMaxWaitForMs)
            timeout = kMaxWaitForMs;
        LOG_INFO("Lab: waitfor \"%s\" (up to %lu ms)", text.c_str(), timeout);
        auto start = std::chrono::steady_clock::now();
        std::string found;
        bool stopped = false;
        {
            std::unique_lock lock(m_watchMutex);
            size_t looked = 0;
            auto check = [&] {
                if (looked > m_lines.size())
                    looked = 0;
                for (; looked < m_lines.size() && found.empty(); ++looked)
                    if (m_lines[looked].find(text) != std::string::npos)
                        found = m_lines[looked];
                return !found.empty() || m_watchStop;
            };
            m_logged.wait_for(lock, std::chrono::milliseconds(timeout), check);
            stopped = m_watchStop;
        }
        long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (found.empty())
        {
            LOG_INFO("Lab: waitfor timed out after %lld ms", ms);
            return stopped ? "stopping" : "timed out after " + std::to_string(ms) + " ms waiting for \"" + text + "\"";
        }
        LOG_INFO("Lab: waitfor found after %lld ms", ms);
        return "found after " + std::to_string(ms) + " ms: " + found;
    }

    bool LabChannel::WaitIo(void* overlapped)
    {
        auto* ov = static_cast<OVERLAPPED*>(overlapped);
        HANDLE events[2] = {m_ioEvent, m_stopEvent};
        if (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0)
            return true;
        CancelIoEx(m_pipe, ov);
        DWORD ignored = 0;
        GetOverlappedResult(m_pipe, ov, &ignored, TRUE);
        return false;
    }

    bool LabChannel::WriteLine(const std::string& text, void* overlapped)
    {
        auto* ov = static_cast<OVERLAPPED*>(overlapped);
        std::string data = text + "\n";
        ResetEvent(m_ioEvent);
        if (!WriteFile(m_pipe, data.data(), static_cast<DWORD>(data.size()), nullptr, ov) &&
            GetLastError() != ERROR_IO_PENDING)
            return false;
        if (!WaitIo(ov))
            return false;
        DWORD wrote = 0;
        return GetOverlappedResult(m_pipe, ov, &wrote, FALSE) && wrote == data.size();
    }

    void LabChannel::Run()
    {
        OVERLAPPED ov{};
        ov.hEvent = m_ioEvent;
        auto stopping = [&] { return WaitForSingleObject(m_stopEvent, 0) == WAIT_OBJECT_0; };
        while (!stopping())
        {
            ResetEvent(m_ioEvent);
            if (!ConnectNamedPipe(m_pipe, &ov))
            {
                DWORD error = GetLastError();
                if (error == ERROR_IO_PENDING)
                {
                    if (!WaitIo(&ov))
                        return;
                }
                else if (error != ERROR_PIPE_CONNECTED)
                {
                    LOG_WARN("Lab channel: waiting for a tool failed (error %lu)", error);
                    if (WaitForSingleObject(m_stopEvent, 1000) == WAIT_OBJECT_0)
                        return;
                    continue;
                }
            }
            LOG_DEBUG("Lab channel: a tool connected");
            std::string pending;
            bool skipping = false;
            for (bool open = true; open;)
            {
                char buffer[512];
                DWORD got = 0;
                ResetEvent(m_ioEvent);
                if (!ReadFile(m_pipe, buffer, sizeof(buffer), nullptr, &ov) && GetLastError() != ERROR_IO_PENDING)
                    break;
                if (!WaitIo(&ov))
                    return;
                if (!GetOverlappedResult(m_pipe, &ov, &got, FALSE) || got == 0)
                    break;
                pending.append(buffer, got);
                for (size_t end; open && (end = pending.find('\n')) != std::string::npos;)
                {
                    std::string line = pending.substr(0, end);
                    pending.erase(0, end + 1);
                    if (skipping)
                    {
                        skipping = false;
                        continue;
                    }
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    bool waitFor = line.compare(0, 8, "waitfor ") == 0;
                    if (!waitFor)
                        Watch(true);
                    std::string answer = line.size() > kMaxLabLine ? "refused: line too long" :
                        HasControlCharacters(line) ? "refused: control characters" :
                        waitFor ? WaitFor(line) : Ask(line);
                    open = !stopping() && WriteLine(answer, &ov);
                }
                if (open && pending.size() > kMaxLabLine)
                {
                    pending.clear();
                    if (!skipping)
                        open = WriteLine("refused: line too long", &ov);
                    skipping = true;
                }
            }
            if (stopping())
                return;
            DisconnectNamedPipe(m_pipe);
            LOG_DEBUG("Lab channel: the tool left");
        }
    }
}
