#pragma once
/*
 * automation.h —— Moonlight 自动化桥
 *
 * 目的：让外部进程（Python 识别脚本）能够
 *   1. 直接读取当前解码画面（不需要 PrintWindow，也不需要窗口可见）
 *   2. 直接通过串流协议发送鼠标点击（不碰本地鼠标，不抢前台窗口）
 *
 * 两条命名管道：
 *   \\.\pipe\ml-frame-<pid>   Moonlight 作服务端，向外推最新帧
 *                            头：width(u32) height(u32) stride(u32) bytes(u32)，随后为 BGRA 数据
 *   \\.\pipe\ml-input-<pid>   Moonlight 作客户端，连上外部服务端后读点击指令
 *                            每 12 字节：x(i32) y(i32) hold_ms(i32)
 *
 * 集成方式见同目录 README.md。
 */

#include <atomic>
#include <cstdint>
#include <thread>

class AutomationBridge {
public:
    static AutomationBridge& instance();

    /** 会话开始（连接成功后）调用：创建帧管道服务，并尝试连接指令管道。 */
    void start();

    /** 会话结束调用：关闭管道与线程。 */
    void stop();

    /** 外部是否已连接并需要帧。解码线程可据此跳过耗时的格式转换。 */
    bool needsFrame() const;

    /**
     * 解码线程每解出一帧就调用一次。
     * @param data   BGRA 像素起始地址
     * @param width  像素宽
     * @param height 像素高
     * @param stride 每行字节数（BGRA 下通常是 width*4）
     *
     * 内部会做一次 memcpy 到共享缓冲，带锁，开销约 1~2ms（2560x1070）。
     * 若外部没有连上，直接丢弃，不阻塞解码线程。
     */
    void submitFrame(const uint8_t* data, int width, int height, int stride);

    /** 追加一行带时间戳的日志到 %TEMP%\ml-automation.log，打开失败时静默忽略。 */
    static void debugLog(const char* fmt, ...);

private:
    AutomationBridge() = default;
    ~AutomationBridge();
    AutomationBridge(const AutomationBridge&) = delete;
    AutomationBridge& operator=(const AutomationBridge&) = delete;

    void frameServerLoop();     // 帧管道：监听 + 推帧
    void inputClientLoop();     // 指令管道：连接 + 读指令 + 发送点击

    std::atomic<bool> m_Running{false};
    std::thread m_FrameThread;
    std::thread m_InputThread;

    // 帧缓冲（只保留最新一帧）
    void* m_FrameLock = nullptr;
    uint8_t* m_FrameBuf = nullptr;
    int m_FrameW = 0;
    int m_FrameH = 0;
    int m_FrameStride = 0;
    std::atomic<bool> m_FrameDirty{false};
    std::atomic<bool> m_ClientConnected{false};
};
