#include <Arduino.h>
#include <SD.h>
#include <algorithm>
#include <vector>
#include "esp_system.h"

#include "shell.h"
#include "shared.h"
#include "utils.h"

/* 串口命令行，只读 SD 卡：ls / cd / pwd / cat / sd / help。
 *
 * 两条设计约束：
 *  1) 只在 !feature_active 时读串口 —— Tools → Serial Monitor 也在读同一个 UART，
 *     两个读者会互相吞字节。
 *  2) 输出循环里定期 delay(1) —— 大文件 cat 时给 IDLE 任务和状态栏任务让出 CPU，
 *     否则 loopTask 会把看门狗喂崩。 */

namespace {

constexpr size_t kLineMax = 160;
constexpr int kMaxPathSegs = 24;
constexpr size_t kDefaultCatBytes = 4096;
constexpr size_t kMaxCatBytes = 65536;

char s_line[kLineMax];
size_t s_len = 0;
bool s_lastWasCR = false;
String s_cwd = "/";

/*──────────────── 路径工具 ────────────────*/

String normalizePath(const String& raw) {
    String segs[kMaxPathSegs];
    int n = 0;
    const int len = (int)raw.length();
    int i = 0;
    while (i < len) {
        while (i < len && raw[i] == '/') i++;
        const int start = i;
        while (i < len && raw[i] != '/') i++;
        String seg = raw.substring(start, i);
        if (seg.length() == 0 || seg == ".") {
            continue;
        }
        if (seg == "..") {
            if (n > 0) n--;
            continue;
        }
        if (n < kMaxPathSegs) segs[n++] = seg;
    }
    String out;
    for (int k = 0; k < n; k++) {
        out += '/';
        out += segs[k];
    }
    return out.length() ? out : String("/");
}

String resolvePath(const String& arg) {
    if (arg.length() == 0) return s_cwd;
    if (arg[0] == '/') return normalizePath(arg);
    if (s_cwd == "/") return normalizePath("/" + arg);
    return normalizePath(s_cwd + "/" + arg);
}

String baseName(const char* path) {
    if (!path) return String();
    const char* slash = strrchr(path, '/');
    return String(slash ? slash + 1 : path);
}

String humanSize(uint64_t bytes) {
    char buf[24];
    if (bytes >= 1024ull * 1024ull) {
        snprintf(buf, sizeof(buf), "%.1f MB", (double)bytes / 1048576.0);
    } else if (bytes >= 1024ull) {
        snprintf(buf, sizeof(buf), "%.1f KB", (double)bytes / 1024.0);
    } else {
        snprintf(buf, sizeof(buf), "%u B", (unsigned)bytes);
    }
    return String(buf);
}

/*──────────────── 输出辅助 ────────────────*/

void prompt() { BOARD_UART.printf("esp32-div:%s> ", s_cwd.c_str()); }

void usageError(const char* text) { BOARD_UART.printf("err: %s\r\n", text); }

/* 文本文件逐行输出；行超长会被截断并标记。
 * 不用 readBytesUntil：它带 Stream 超时，文件末尾没有换行时会白等 1 秒。 */
void dumpText(File& f, size_t limit) {
    char buf[200];
    size_t consumed = 0;
    size_t lines = 0;
    while (consumed < limit) {
        size_t n = 0;
        bool eof = false;
        while (n < sizeof(buf) - 1 && consumed < limit) {
            const int ch = f.read();
            if (ch < 0) {
                eof = true;
                break;
            }
            consumed++;
            if (ch == '\n') break;
            if (ch != '\r') buf[n++] = (char)ch;
        }
        buf[n] = 0;
        if (n == sizeof(buf) - 1) BOARD_UART.print("[truncated] ");
        BOARD_UART.println(buf);
        if ((++lines % 64) == 0) delay(1);   // 喂狗 + 让出 CPU
        if (eof) break;
    }
}

/* 二进制按 16 字节一行 hexdump。 */
void dumpHex(File& f, size_t limit) {
    uint8_t buf[16];
    size_t off = 0;
    while (off < limit) {
        const size_t want = std::min(sizeof(buf), limit - off);
        const size_t n = f.read(buf, want);
        if (n == 0) break;

        char hex[3 * 16 + 2];
        char ascii[17];
        size_t h = 0;
        for (size_t i = 0; i < 16; i++) {
            if (i < n) {
                snprintf(hex + h, sizeof(hex) - h, "%02X ", buf[i]);
                ascii[i] = (buf[i] >= 0x20 && buf[i] < 0x7F) ? (char)buf[i] : '.';
            } else {
                snprintf(hex + h, sizeof(hex) - h, "   ");
                ascii[i] = ' ';
            }
            h += 3;
            if (i == 7) hex[h++] = ' ';   // 8 字节后的分隔空格
        }
        hex[h] = 0;
        ascii[16] = 0;
        BOARD_UART.printf("%08X  %s |%s|\r\n", (unsigned)off, hex, ascii);
        off += n;
        if ((off % 512) == 0) delay(1);
    }
}

/*──────────────── 命令实现 ────────────────*/

void cmdHelp() {
    BOARD_UART.println("commands:");
    BOARD_UART.println("  help              show this list");
    BOARD_UART.println("  pwd               print current directory");
    BOARD_UART.println("  ls [path]         list directory (or one file)");
    BOARD_UART.println("  cd [path]         change directory ('cd /' goes to root)");
    BOARD_UART.println("  cat <file> [n]    print file content, default 4096 bytes");
    BOARD_UART.println("  sd                SD mount state and capacity");
    BOARD_UART.println("  reboot            reboot system");
    BOARD_UART.println("notes:");
    BOARD_UART.println("  - binary files are shown as hexdump automatically");
    BOARD_UART.println("  - serial monitor pauses this shell while a feature is open");
}

void cmdSd() {
    if (!isSDCardAvailable()) {
        BOARD_UART.println("SD: not mounted");
        return;
    }
    const uint64_t total = SD.totalBytes();
    const uint64_t used = SD.usedBytes();
    BOARD_UART.println("SD: mounted");
    BOARD_UART.printf("  total %s\r\n", humanSize(total).c_str());
    BOARD_UART.printf("  used  %s\r\n", humanSize(used).c_str());
    BOARD_UART.printf("  free  %s\r\n", humanSize(total > used ? total - used : 0).c_str());
    BOARD_UART.printf("  cwd   %s\r\n", s_cwd.c_str());
}

void cmdLs(const String& arg) {
    if (!isSDCardAvailable()) {
        usageError("SD not mounted");
        return;
    }
    const String path = resolvePath(arg);
    File node = SD.open(path);
    if (!node) {
        BOARD_UART.printf("ls: %s: no such file or directory\r\n", path.c_str());
        return;
    }
    if (!node.isDirectory()) {
        BOARD_UART.printf("  %-36s %10s\r\n", baseName(path.c_str()).c_str(),
                      humanSize(node.size()).c_str());
        node.close();
        return;
    }

    struct Entry {
        String name;
        bool dir;
        uint64_t size;
    };
    std::vector<Entry> entries;
    File f = node.openNextFile();
    while (f) {
        Entry e;
        e.name = baseName(f.name());
        e.dir = f.isDirectory();
        e.size = e.dir ? 0 : (uint64_t)f.size();
        if (e.name.length()) entries.push_back(e);
        f.close();
        f = node.openNextFile();
    }
    node.close();

    if (entries.empty()) {
        BOARD_UART.printf("%s: (empty)\r\n", path.c_str());
        return;
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        if (a.dir != b.dir) return a.dir;   // 目录排前面
        return a.name < b.name;
    });

    BOARD_UART.printf("%s:\r\n", path.c_str());
    uint64_t totalBytes = 0;
    for (const auto& e : entries) {
        if (e.dir) {
            BOARD_UART.printf("  %-36s %10s\r\n", e.name.c_str(), "<DIR>");
        } else {
            BOARD_UART.printf("  %-36s %10s\r\n", e.name.c_str(), humanSize(e.size).c_str());
            totalBytes += e.size;
        }
        delay(1);
    }
    BOARD_UART.printf("%u entries, %s\r\n", (unsigned)entries.size(), humanSize(totalBytes).c_str());
}

void cmdCd(const String& arg) {
    if (!isSDCardAvailable()) {
        usageError("SD not mounted");
        return;
    }
    const String path = resolvePath(arg);
    File node = SD.open(path);
    if (!node) {
        BOARD_UART.printf("cd: %s: no such file or directory\r\n", path.c_str());
        return;
    }
    if (!node.isDirectory()) {
        BOARD_UART.printf("cd: %s: not a directory\r\n", path.c_str());
        node.close();
        return;
    }
    node.close();
    s_cwd = path;
}

void cmdCat(const String& fileArg, long requested) {
    if (fileArg.length() == 0) {
        usageError("usage: cat <file> [maxBytes]");
        return;
    }
    if (!isSDCardAvailable()) {
        usageError("SD not mounted");
        return;
    }
    const String path = resolvePath(fileArg);
    File f = SD.open(path, FILE_READ);
    if (!f) {
        BOARD_UART.printf("cat: %s: no such file or directory\r\n", path.c_str());
        return;
    }
    if (f.isDirectory()) {
        BOARD_UART.printf("cat: %s: is a directory (use ls)\r\n", path.c_str());
        f.close();
        return;
    }
    const size_t size = f.size();
    if (size == 0) {
        BOARD_UART.printf("cat: %s: empty file\r\n", path.c_str());
        f.close();
        return;
    }

    size_t limit = kDefaultCatBytes;
    if (requested > 0) limit = (size_t)requested;
    if (limit > kMaxCatBytes) limit = kMaxCatBytes;
    if (limit > size) limit = size;

    // 探测是否二进制：控制字符或 NUL 直接判定为二进制，改走 hexdump。
    uint8_t probe[256];
    const size_t pn = f.read(probe, sizeof(probe));
    bool binary = false;
    for (size_t i = 0; i < pn; i++) {
        const uint8_t b = probe[i];
        if (b == 0 || b == 0x7F || b < 0x09 || (b > 0x0D && b < 0x20)) {
            binary = true;
            break;
        }
    }
    f.seek(0);

    BOARD_UART.printf("--- %s (%s%s) ---\r\n", path.c_str(), humanSize(size).c_str(),
                  binary ? ", binary" : "");
    if (binary) {
        dumpHex(f, limit);
    } else {
        dumpText(f, limit);
    }
    if (limit < size) {
        BOARD_UART.printf("--- truncated at %s of %s, use: cat %s %u ---\r\n",
                      humanSize(limit).c_str(), humanSize(size).c_str(), fileArg.c_str(),
                      (unsigned)std::min<size_t>(size, kMaxCatBytes));
    } else {
        BOARD_UART.println("--- end ---");
    }
    f.close();
}

/*──────────────── 解析与分发 ────────────────*/

void execute(char* line) {
    std::vector<String> tok;
    {
        String s(line);
        int i = 0;
        const int len = (int)s.length();
        while (i < len) {
            while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
            const int start = i;
            while (i < len && s[i] != ' ' && s[i] != '\t') i++;
            if (i > start) tok.push_back(s.substring(start, i));
            if (tok.size() >= 4) break;
        }
    }
    if (tok.empty()) return;

    String cmd = tok[0];
    cmd.toLowerCase();
    const String arg1 = tok.size() > 1 ? tok[1] : String();
    const long num = tok.size() > 2 ? tok[2].toInt() : -1;

    if (cmd == "help" || cmd == "?") {
        cmdHelp();
    } else if (cmd == "pwd") {
        BOARD_UART.println(s_cwd);
    } else if (cmd == "ls" || cmd == "dir") {
        cmdLs(arg1);
    } else if (cmd == "cd") {
        cmdCd(arg1);
    } else if (cmd == "cat" || cmd == "type") {
        cmdCat(arg1, num);
    } else if (cmd == "sd" || cmd == "df") {
        cmdSd();
    } else if (cmd == "reboot") {
        esp_restart();
    } else {
        BOARD_UART.printf("unknown command: %s (try 'help')\r\n", cmd.c_str());
    }
}

}  // namespace

/*──────────────── 对外接口 ────────────────*/

namespace SerialShell {

void begin() {
    BOARD_UART.println();
    BOARD_UART.println("[shell] SD console ready, type 'help' for commands");
    prompt();
}

void poll() {
    // 有功能界面在用串口（Serial Monitor）时完全让路。
    if (feature_active) {
        return;
    }

    while (BOARD_UART.available()) {
        const int c = BOARD_UART.read();
        if (c < 0) break;

        if (c == '\r' || c == '\n') {
            // 吃掉 "\r\n" 里的第二个字符，避免同一条命令执行两次。
            if (c == '\n' && s_lastWasCR) {
                s_lastWasCR = false;
                continue;
            }
            s_lastWasCR = (c == '\r');
            BOARD_UART.println();
            if (s_len > 0) {
                s_line[s_len] = 0;
                execute(s_line);
            }
            s_len = 0;
            prompt();
            continue;
        }
        s_lastWasCR = false;

        if (c == 0x7F || c == 0x08) {   // 退格
            if (s_len > 0) {
                s_len--;
                BOARD_UART.print("\b \b");
            }
            continue;
        }
        if (c < 0x20) continue;         // 其它控制字符忽略

        if (s_len < kLineMax - 1) {
            s_line[s_len++] = (char)c;
            BOARD_UART.write((uint8_t)c);   // 回显
        }
    }
}

}  // namespace SerialShell
