// Log.h - 后台进程文件日志（header-only）
// 写入 %ProgramData%\VNewCam\logs\backend_YYYYMMDD.log（按天切分，UTF-8 带 BOM），
// 线程安全，无控制台依赖。
// 同时维护最近日志环形缓冲 + 实时推送 sink（UI 日志列表框数据源）。
#pragma once

#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <functional>
#include <mutex>
#include <share.h>      // _SH_DENYWR
#include <string>
#include <vector>

namespace vcam {

inline const std::string& LogDir();   // 供 LogState::RotateLocked 用，定义在下方

// 本地日期串 YYYYMMDD，用于按天切分日志文件
inline std::string LogDateStamp()
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[16];
    snprintf(buf, sizeof buf, "%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
    return std::string(buf);
}

// 跨 TU 共享的日志状态（函数内 static 保证唯一实例）
struct LogState {
    std::mutex mtx;
    std::vector<std::string> ring;                       // 最近日志
    std::function<void(const std::string& line)> sink;   // 实时推送回调
    FILE* file = nullptr;   // 长驻日志句柄（LogOpen 打开，进程退出前 LogClose）
    std::string curDate;    // 当前句柄对应的日期，跨天时自动换文件
    ULONGLONG lastFlushMs = 0;  // 上次 fflush 时刻（GetTickCount64），用于节流

    // 切到 date 对应的日志文件。调用者【必须已持有 mtx】。
    // 这里不能调 LogClose/LogOpen —— 那两个会再加同一把锁（std::mutex 非递归）。
    void RotateLocked(const char* date)
    {
        if (file != nullptr && curDate == date)
            return;

        if (file != nullptr) {
            fclose(file);
            file = nullptr;
        }
        const std::string path = LogDir() + "\\backend_" + date + ".log";

        // 新文件（不存在或大小为 0）先写 UTF-8 BOM。
        // 日志含大量中文：源码以 /utf-8 编译、落盘字节本来就是 UTF-8，但缺 BOM
        // 时记事本等按系统 ANSI(GBK) 解码会整片乱码。加 BOM 后各类查看器都能
        // 正确识别 —— 文件编码没变，只是补上标识。
        bool isNew = true;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fad))
            isNew = (fad.nFileSizeHigh == 0 && fad.nFileSizeLow == 0);

        FILE* f = _fsopen(path.c_str(), "a", _SH_DENYWR);
        if (f == nullptr)
            return;                 // 打不开：保持降级路径，下次 LogLine 再试
        if (isNew) {
            static const unsigned char kBom[3] = { 0xEF, 0xBB, 0xBF };
            fwrite(kBom, 1, 3, f);
            fflush(f);
        }
        file = f;
        curDate = date;
    }
};
inline LogState& LogStateRef()
{
    static LogState s;
    return s;
}

/// <summary>设置日志实时推送回调（后台 -> UI 广播 log 事件）。</summary>
inline void SetLogSink(std::function<void(const std::string& line)> sink)
{
    std::lock_guard<std::mutex> lock(LogStateRef().mtx);
    LogStateRef().sink = std::move(sink);
}

/// <summary>取出最近日志（供新连接客户端补发）。</summary>
inline void GetRecentLogs(std::vector<std::string>& out)
{
    std::lock_guard<std::mutex> lock(LogStateRef().mtx);
    out = LogStateRef().ring;
}

inline const std::string& LogDir()
{
    // 用"静态局部变量初始化"而不是"static + if(empty) 懒赋值"：
    // 后者是【判断 + 赋值】两步，没有任何同步 —— 并发首次进入会同时写同一个
    // std::string（未定义行为）。调用方包括库内的解码 / 推流线程（经 IpcTrace /
    // VCamLogLine），是真正的多线程场景。C++11 保证函数内静态变量只初始化一次。
    static const std::string dir = []() -> std::string {
        char buf[MAX_PATH] = {};
        std::string d;
        // 优先用 %ProgramData%\VNewCam，失败退回 exe 目录
        if (GetEnvironmentVariableA("ProgramData", buf, sizeof buf) > 0) {
            std::string base = std::string(buf) + "\\VNewCam";
            CreateDirectoryA(base.c_str(), nullptr);      // 逐级创建
            d = base + "\\logs";
            CreateDirectoryA(d.c_str(), nullptr);
        } else {
            GetModuleFileNameA(nullptr, buf, sizeof buf);
            std::string p = buf;
            auto pos = p.find_last_of('\\');
            d = (pos == std::string::npos) ? ".\\logs" : p.substr(0, pos + 1) + "logs";
            CreateDirectoryA(d.c_str(), nullptr);
        }
        return d;
    }();
    return dir;
}

inline std::string LogFilePath()
{
    return LogDir() + "\\backend_" + LogDateStamp() + ".log";
}

/// <summary>进程启动时打开一次日志文件并长期持有。
///
/// 共享模式 _SH_DENYWR（等价 FILE_SHARE_READ）：本进程独占写，其它进程
/// （记事本 / tail / 日志查看器）只能读 —— 这正是"共享读、独占写"的语义，
/// 可避免与外部写入者交错破坏行边界。
///
/// 相比原来"每写一行 open / fflush / close"：
///   - 省掉每行一次 CreateFile + CloseHandle，而且原来这段是在持有
///     LogState 锁的情况下做的，推流线程、EvtThread 都会堵在这把锁上；
///   - 代价：句柄长期占用，当天的文件运行期无法被外部删除 / 重命名。
///
/// 按天切分：文件名带 YYYYMMDD，跨天时 LogLine 会自动换文件（长驻句柄不会
/// 自己跟随日期变化）。新文件写入前补 UTF-8 BOM。
///
/// 打开失败（例如文件被外部以独占方式短暂占用）不致命：LogLine 会降级回
/// 每行 open/close，日志不会丢。</summary>
inline void LogOpen()
{
    LogState& s = LogStateRef();
    std::lock_guard<std::mutex> lock(s.mtx);
    s.RotateLocked(LogDateStamp().c_str());
}

/// <summary>关闭日志文件。应在进程退出前显式调用 —— 长驻句柄不会自动 flush，
/// 且日志模块的函数内 static 在全局对象析构之后可能已销毁，靠析构兜底不可靠。</summary>
inline void LogClose()
{
    LogState& s = LogStateRef();
    std::lock_guard<std::mutex> lock(s.mtx);
    if (s.file != nullptr) {
        fclose(s.file);
        s.file = nullptr;
    }
    s.curDate.clear();
}

/* ---- 日志保留过滤（用户口径）----
 * 只保留这六类，其它一律【不落盘、不进环形缓冲、不推给界面】：
 *   ① 设备【加载】：各库 / 后端挂载设备时打的 "已挂载"
 *   ② 设备【卸载】："已卸载"
 *   ③ 【开始 / 停止播放】：库内 SET_INTERFACE 的 "→ 开流" / "→ 停流"，
 *      以及主机开合流的 "开始播放" / "停止播放"
 *   ④ 【安装驱动结果】："[Drv] ... install OK ..."
 *   ⑤ 【卸载驱动结果】："[Drv] ... uninstall: ... -> OK|FAIL"
 *      （带冒号，避开 UninstallDriver( 那条"开始卸载"的行）
 *   ⑥ 安装 / 卸载失败的兜底字样
 * 【不重写历史】过滤只作用于"从此以后"新产生的行，已有的日志文件内容原样保留。
 * 需要临时恢复全量（排查用）：设环境变量 VCAM_LOG_ALL=1 再启动后台。
 * 口径要调就改下面这张表 —— 白名单只增不减最省事。 */
inline bool LogKeepLine(const char* line)
{
    static const char* kKeep[] = {
        /* ① 界面操作的结果（后端打的【带设备名】的中文行）—— 库里那些
         *    "port=N … 已挂载"、"SET_INTERFACE if=… " 属于开发口径，一律不出现在
         *    Release 里（Debug 照旧全量）。 */
        "已添加设备", "已修改设备", "已删除设备",
        "已加载设备", "已卸载设备", "加载设备失败", "卸载设备失败",
        /* ③ 播放 / 停止播放：只认后端打的"开播：<设备名>" / "关播：<设备名>"。
         *    库里那句 "port=N SET_INTERFACE if=… alt=… → 开播" 是开发口径（带内部
         *    字段），Release 不显示 —— 所以这里【不能】只写 "开播"，
         *    否则会把库里那句一起放进来。 */
        "开播：", "关播：",
        /* ④⑤ 驱动结果：同上，只认后端打的"驱动安装成功：… / 驱动卸载失败：…"，
         *    不认 DriverManager 里带计数的详细行（"install OK" / "uninstall: …"）。 */
        "驱动安装成功：", "驱动安装失败：", "驱动卸载成功：", "驱动卸载失败：",
    };
    for (const char* k : kKeep)
        if (strstr(line, k) != nullptr)
            return true;
    return false;
}

inline void LogLine(const char* fmt, ...)
{
    /* 【只在 Release 过滤】Debug 版照旧全量记录（排查要用），Release 版只留白名单
     * 里那六类对用户有意义的事件（见上面 LogKeepLine）；其余不落盘、不进环形缓冲、
     * 不推界面。VCAM_LOG_ALL 设了就回到"全量记录"（Release 现场排查用）。 */
#if !defined(_DEBUG)
    static const bool kLogAll = (getenv("VCAM_LOG_ALL") != nullptr);
#endif

    // 环形缓冲容量：新客户端连上时会把这里的内容补发过去（GetRecentLogs）。
    // 【与前端的关系】UI 端 MainViewModel 的日志列表上限是 500 —— 前端上限必须
    // >= 本值，否则后端补发的历史会被前端立刻截断（日志面板看起来"少了一截"）。
    // 两处是独立常量（分属两个进程，无法共享），改动时请同步检查另一处。
    static constexpr size_t kMaxLogs = 200;
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    // 日期串复用这次 GetLocalTime：按天切分要比较日期，不能再取一次
    char dateBuf[16];
    snprintf(dateBuf, sizeof dateBuf, "%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
    char line[2304];
    snprintf(line, sizeof line, "%04u-%02u-%02u %02u:%02u:%02u.%03u %s",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
             st.wMilliseconds, buf);

#if !defined(_DEBUG)
    /* Release：只留白名单里那六类（见 LogKeepLine）——其余不落盘、不进环形缓冲、
     * 不推界面。Debug：一条都不丢，全量记录。 */
    if (!kLogAll && !LogKeepLine(line))
        return;
#endif

    std::function<void(const std::string&)> cb;
    {
        std::lock_guard<std::mutex> lock(LogStateRef().mtx);

        // 跨天自动换文件（长驻句柄不会自己跟随日期变化）；同一天内是空操作。
        LogStateRef().RotateLocked(dateBuf);

        // 源码以 /utf-8 编译，日志已是 UTF-8，直接原样落盘/入环形缓冲/广播。
        // 优先用长驻句柄；未调用 LogOpen() 或打开失败时降级为每行 open/close。
        // 长驻模式下不能靠 fclose 兜底，需要显式 fflush（下方按时间节流）——
        // 进程被强杀 / 崩溃时只丢最后一次 flush 之后的内容，与原实现的持久性一致。
        FILE* f = LogStateRef().file;
        if (f != nullptr) {
            fprintf(f, "%s\n", line);
            // 不再每行 fflush：每写一行就同步刷一次盘，而这段是在持有 LogState
            // 锁的状态下执行的，日志密集时会把所有调用线程（推流线程 / IPC 线程
            // / EvtThread）都堵在这把锁上排队等磁盘 I/O。
            // 改为时间节流（500ms 刷一次）：崩溃时最多丢 500ms 内的日志，与上面
            // "进程被强杀只丢最后一次 flush 之后内容"的权衡一致。
            // GetTickCount64 回绕时无符号减法会得到极大值，只会多刷一次，无害。
            const ULONGLONG nowMs = GetTickCount64();
            if (nowMs - LogStateRef().lastFlushMs >= 500) {
                fflush(f);
                LogStateRef().lastFlushMs = nowMs;
            }
        } else {
            FILE* tmp = fopen(LogFilePath().c_str(), "a");
            if (tmp) {
                fprintf(tmp, "%s\n", line);
                fclose(tmp);
            }
        }
        // 环形缓冲
        LogStateRef().ring.push_back(line);
        if (LogStateRef().ring.size() > kMaxLogs)
            LogStateRef().ring.erase(LogStateRef().ring.begin(),
                                     LogStateRef().ring.begin() + (LogStateRef().ring.size() - kMaxLogs));
        cb = LogStateRef().sink;
    }

    // 锁外调用 sink，避免与 Broadcast 内部锁交叉死锁
    if (cb)
        cb(line);
}

} // namespace vcam
