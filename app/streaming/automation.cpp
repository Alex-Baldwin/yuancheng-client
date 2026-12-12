/*
 * automation.cpp —— Moonlight 自动化桥实现
 *
 * 只在 Windows 下编译（用到 Win32 命名管道）。
 * 发点击走 moonlight-common-c 的输入协议，因此：
 *   - 不需要 SetCursorPos / SetForegroundWindow
 *   - 不影响本地鼠标键盘
 *   - 目标窗口被遮挡或最小化也能工作（帧来自解码缓冲，不是屏幕）
 */

#include "automation.h"

// Use the compiler's own platform macro rather than Qt's Q_OS_WIN: this
// translation unit includes no Qt headers, so Q_OS_WIN would never be defined
// and the whole implementation would compile away, leaving undefined symbols
// at link time.
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <string>

// moonlight-common-c 的输入 API
#include "Limelight.h"

namespace {

inline void lockInit(void*& cs) {
    if (!cs) {
        auto* p = new CRITICAL_SECTION();
        InitializeCriticalSection(p);
        cs = p;
    }
}

std::string framePipeName() {
    char buf[64];
    snprintf(buf, sizeof(buf), "\\\\.\\pipe\\ml-frame-%lu",
             static_cast<unsigned long>(GetCurrentProcessId()));
    return buf;
}

std::string inputPipeName() {
    char buf[64];
    snprintf(buf, sizeof(buf), "\\\\.\\pipe\\ml-input-%lu",
             static_cast<unsigned long>(GetCurrentProcessId()));
    return buf;
}

}  // namespace

AutomationBridge& AutomationBridge::instance() {
    static AutomationBridge s;
    return s;
}

AutomationBridge::~AutomationBridge() {
    stop();
    if (m_FrameBuf) {
        delete[] m_FrameBuf;
        m_FrameBuf = nullptr;
    }
}

void AutomationBridge::start() {
    if (m_Running.exchange(true)) {
        return;
    }
    lockInit(m_FrameLock);
    m_FrameThread = std::thread(&AutomationBridge::frameServerLoop, this);
    m_InputThread = std::thread(&AutomationBridge::inputClientLoop, this);
}

void AutomationBridge::stop() {
    if (!m_Running.exchange(false)) {
        return;
    }
    // 关掉管道以唤醒阻塞中的 ConnectNamedPipe / ReadFile
    HANDLE h = CreateFileA(framePipeName().c_str(), GENERIC_READ, 0, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = CreateFileA(inputPipeName().c_str(), GENERIC_WRITE, 0, nullptr,
                    OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);

    if (m_FrameThread.joinable()) m_FrameThread.join();
    if (m_InputThread.joinable()) m_InputThread.join();
}

bool AutomationBridge::needsFrame() const {
    const bool running = m_Running.load();
    const bool connected = m_ClientConnected.load();
    static int s_probeCount = 0;
    if ((++s_probeCount % 2000) == 1) {
        debugLog("needsFrame #%d: running=%d connected=%d",
                 s_probeCount, running ? 1 : 0, connected ? 1 : 0);
    }
    return running && connected;
}

void AutomationBridge::submitFrame(const uint8_t* data, int width, int height, int stride) {
    static int s_submitCount = 0;
    if (++s_submitCount % 100 == 1) {
        debugLog("submitFrame #%d %dx%d stride=%d data=%p running=%d connected=%d",
                 s_submitCount, width, height, stride, static_cast<const void*>(data),
                 static_cast<int>(m_Running.load()),
                 static_cast<int>(m_ClientConnected.load()));
    }
    if (!m_Running || !data || width <= 0 || height <= 0) {
        return;
    }
    if (!m_FrameLock) {
        lockInit(m_FrameLock);
    }
    auto* cs = static_cast<CRITICAL_SECTION*>(m_FrameLock);

    EnterCriticalSection(cs);
    const size_t need = static_cast<size_t>(stride) * height;
    if (!m_FrameBuf || m_FrameW != width || m_FrameH != height || m_FrameStride != stride) {
        delete[] m_FrameBuf;
        m_FrameBuf = new uint8_t[need];
        m_FrameW = width;
        m_FrameH = height;
        m_FrameStride = stride;
    }
    memcpy(m_FrameBuf, data, need);
    m_FrameDirty.store(true, std::memory_order_release);
    LeaveCriticalSection(cs);
}

void AutomationBridge::frameServerLoop() {
    const std::string pipe = framePipeName();
    debugLog("frame: loop enter");

    while (m_Running) {
        HANDLE h = CreateNamedPipeA(
            pipe.c_str(),
            PIPE_ACCESS_OUTBOUND,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES, 4 * 1024 * 1024, 4 * 1024 * 1024, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            debugLog("frame: create failed err=%lu", GetLastError());
            Sleep(500);
            continue;
        }

        BOOL ok = ConnectNamedPipe(h, nullptr) ||
                  GetLastError() == ERROR_PIPE_CONNECTED;
        debugLog("frame: connect ok=%d err=%lu", ok ? 1 : 0, ok ? 0UL : GetLastError());
        if (!ok) {
            CloseHandle(h);
            Sleep(200);
            continue;
        }
        m_ClientConnected.store(true);
        debugLog("frame: connected=true");

        auto* cs = static_cast<CRITICAL_SECTION*>(m_FrameLock);
        bool alive = true;
        DWORD lastAliveCheck = GetTickCount();
        DWORD lastHeartbeat = GetTickCount();
        while (m_Running && alive) {
            // 定期探测客户端是否还在。注意不能用 PeekNamedPipe：
            // 它是读操作，对 PIPE_ACCESS_OUTBOUND 的管道必然失败，
            // 会把正常连接误判为断开。GetNamedPipeClientProcessId 才是正确做法。
            const DWORD nowTick = GetTickCount();
            if (nowTick - lastAliveCheck >= 1000) {
                lastAliveCheck = nowTick;
                ULONG clientPid = 0;
                if (!GetNamedPipeClientProcessId(h, &clientPid) || clientPid == 0) {
                    alive = false;
                    break;
                }
            }

            if (!m_FrameDirty.exchange(false)) {
                // 没有新帧时每 500ms 发一个空包头（全零）当心跳。两个作用：
                //   1. 让对端确认连接仍然活着；
                //   2. 客户端如果已经异常退出，WriteFile 会立刻失败，我们就能
                //      及时 alive=false 断开并重建实例。否则这个实例会被一直
                //      占着，后续连接全部 ERROR_PIPE_BUSY(231)。
                const DWORD hbTick = GetTickCount();
                if (hbTick - lastHeartbeat >= 500) {
                    lastHeartbeat = hbTick;
                    struct { uint32_t w, h, stride, bytes; } hb = { 0, 0, 0, 0 };
                    DWORD hbWritten = 0;
                    if (!WriteFile(h, &hb, sizeof(hb), &hbWritten, nullptr) ||
                        hbWritten != sizeof(hb)) {
                        alive = false;
                        break;
                    }
                }
                Sleep(4);          // 没有新帧时轻量等待，避免空转
                continue;
            }

            // 拷一份出来再写，避免长时间持锁阻塞解码线程
            int w, h_, stride;
            uint8_t* snapshot = nullptr;
            EnterCriticalSection(cs);
            w = m_FrameW; h_ = m_FrameH; stride = m_FrameStride;
            const size_t bytes = static_cast<size_t>(stride) * h_;
            if (m_FrameBuf && bytes > 0) {
                snapshot = new uint8_t[bytes];
                memcpy(snapshot, m_FrameBuf, bytes);
            }
            LeaveCriticalSection(cs);

            if (!snapshot) {
                continue;
            }

            struct { uint32_t w, h, stride, bytes; } hdr;
            hdr.w = static_cast<uint32_t>(w);
            hdr.h = static_cast<uint32_t>(h_);
            hdr.stride = static_cast<uint32_t>(stride);
            hdr.bytes = static_cast<uint32_t>(stride * h_);

            DWORD written = 0;
            if (!WriteFile(h, &hdr, sizeof(hdr), &written, nullptr) ||
                written != sizeof(hdr)) {
                alive = false;
            } else if (!WriteFile(h, snapshot, hdr.bytes, &written, nullptr) ||
                       written != hdr.bytes) {
                alive = false;
            }

            delete[] snapshot;
        }

        debugLog("frame: inner exit alive=%d running=%d", alive ? 1 : 0,
                 m_Running.load() ? 1 : 0);
        m_ClientConnected.store(false);
        debugLog("frame: connected=false");
        DisconnectNamedPipe(h);
        CloseHandle(h);
        debugLog("frame: disconnected, rebuild");
    }
}

void AutomationBridge::debugLog(const char* fmt, ...) {
    char path[MAX_PATH];
    const DWORD len = GetTempPathA(MAX_PATH, path);
    if (len == 0 || len >= MAX_PATH) {
        return;
    }
    if (strcat_s(path, MAX_PATH, "ml-automation.log") != 0) {
        return;
    }

    FILE* fp = nullptr;
    if (fopen_s(&fp, path, "a") != 0 || fp == nullptr) {
        return;
    }

    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(fp, "%04d-%02d-%02d %02d:%02d:%02d.%03d ",
            st.wYear, st.wMonth, st.wDay,
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    va_end(ap);

    fputc('\n', fp);
    fclose(fp);
}

void AutomationBridge::inputClientLoop() {
    const std::string pipe = inputPipeName();

    while (m_Running) {
        HANDLE h = CreateFileA(pipe.c_str(), GENERIC_READ, 0, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            Sleep(500);            // 外部还没准备好，稍后重试
            continue;
        }

        // 协议：5 个 int32
        //   cmd[0] = 1 点击：{1, x, y, holdMs, 0}
        //   cmd[0] = 2 拖动：{2, x1, y1, x2, y2}
        int32_t cmd[5];
        while (m_Running) {
            DWORD got = 0;
            if (!ReadFile(h, cmd, sizeof(cmd), &got, nullptr)) {
                break;             // 外部断开
            }
            if (got == 12) {
                // 旧协议 {x, y, hold}：当普通点击处理。
                // 兼容旧工具可以避免"长度不符就关管道"导致点击全部失败。
                cmd[3] = cmd[2];   // holdMs
                cmd[2] = cmd[1];   // y
                cmd[1] = cmd[0];   // x
                cmd[0] = 1;        // kind = 点击
            } else if (got != sizeof(cmd)) {
                break;             // 协议对不上，等外部重连
            }

            const int kind = cmd[0];
            const bool isDrag = (kind == 2);

            const int x = cmd[1];
            const int y = cmd[2];
            const int holdMs = (!isDrag && cmd[3] > 0) ? cmd[3] : 150;
            const int x2 = isDrag ? cmd[3] : 0;
            const int y2 = isDrag ? cmd[4] : 0;

            // 参考尺寸用当前视频分辨率，服务端会按比例换取真实屏幕坐标
            const int refW = m_FrameW > 0 ? m_FrameW : 2560;
            const int refH = m_FrameH > 0 ? m_FrameH : 1070;

            const uint32_t hostFlags = LiGetHostFeatureFlags();
            // 归一化坐标必须是浮点除法：int/int 会截断成 0，触点会钉在左上角
            const float nx = static_cast<float>(x) / static_cast<float>(refW);
            const float ny = static_cast<float>(y) / static_cast<float>(refH);
            const float nx2 = static_cast<float>(x2) / static_cast<float>(refW);
            const float ny2 = static_cast<float>(y2) / static_cast<float>(refH);

            if (isDrag) {
                // 拖动：DOWN -> MOVE x N -> UP
                const int kSteps = 12;
                const int kStepMs = 16;

                if (hostFlags & LI_FF_PEN_TOUCH_EVENTS) {
                    LiSendTouchEvent(LI_TOUCH_EVENT_DOWN, 0, nx, ny,
                                     1.0f, 0.0f, 0.0f, LI_ROT_UNKNOWN);
                    Sleep(20);
                    for (int i = 1; i <= kSteps; ++i) {
                        const float t = static_cast<float>(i) / kSteps;
                        const float mx = nx + (nx2 - nx) * t;
                        const float my = ny + (ny2 - ny) * t;
                        LiSendTouchEvent(LI_TOUCH_EVENT_MOVE, 0, mx, my,
                                         1.0f, 0.0f, 0.0f, LI_ROT_UNKNOWN);
                        Sleep(kStepMs);
                    }
                    Sleep(30);
                    const int upRet = LiSendTouchEvent(LI_TOUCH_EVENT_UP, 0, nx2, ny2,
                                                       0.0f, 0.0f, 0.0f, LI_ROT_UNKNOWN);
                    debugLog("touch_drag %d,%d -> %d,%d up=%d host=0x%08X",
                             x, y, x2, y2, upRet, hostFlags);
                }
                else {
                    // 无触摸支持：用绝对鼠标 + 按住左键拖
                    LiSendMousePositionEvent(static_cast<short>(x), static_cast<short>(y),
                                             static_cast<short>(refW), static_cast<short>(refH));
                    Sleep(20);
                    LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_LEFT);
                    for (int i = 1; i <= kSteps; ++i) {
                        const float t = static_cast<float>(i) / kSteps;
                        LiSendMousePositionEvent(
                            static_cast<short>(x + (x2 - x) * t),
                            static_cast<short>(y + (y2 - y) * t),
                            static_cast<short>(refW), static_cast<short>(refH));
                        Sleep(kStepMs);
                    }
                    Sleep(30);
                    LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_LEFT);
                    debugLog("mouse_drag %d,%d -> %d,%d host=0x%08X",
                             x, y, x2, y2, hostFlags);
                }
                continue;
            }

            if (hostFlags & LI_FF_PEN_TOUCH_EVENTS) {
                // 触摸路径不移动系统光标，按下/抬起之间不需要额外的位置同步
                const int downRet = LiSendTouchEvent(
                    LI_TOUCH_EVENT_DOWN, 0, nx, ny, 1.0f, 0.0f, 0.0f, LI_ROT_UNKNOWN);
                Sleep(holdMs);
                const int upRet = LiSendTouchEvent(
                    LI_TOUCH_EVENT_UP, 0, nx, ny, 0.0f, 0.0f, 0.0f, LI_ROT_UNKNOWN);

                debugLog("touch x=%d y=%d down=%d up=%d norm=%.4f,%.4f host=0x%08X frame=%dx%d",
                         x, y, downRet, upRet, nx, ny, hostFlags, m_FrameW, m_FrameH);
            }
            else {
                const int posRet = LiSendMousePositionEvent(
                    static_cast<short>(x), static_cast<short>(y),
                    static_cast<short>(refW), static_cast<short>(refH));
                Sleep(12);
                const int pressRet = LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_LEFT);
                Sleep(holdMs);
                const int releaseRet = LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_LEFT);

                debugLog("mouse x=%d y=%d pos=%d press=%d release=%d host=0x%08X frame=%dx%d",
                         x, y, posRet, pressRet, releaseRet, hostFlags,
                         m_FrameW, m_FrameH);
            }
        }

        CloseHandle(h);
    }
}

#endif  // _WIN32
