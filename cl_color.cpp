// cl_color.cpp - compiler launcher: runs the given command and colorizes
// MSVC diagnostics (path, line/col, severity, code, message, caret) with ANSI codes.
// Build: cl /nologo /O2 /EHsc /std:c++17 /MT cl_color.cpp
//
// Env:
//   CL_COLOR=auto|always|never   (default auto: color only if stdout is a console)
//                                 also accepts 1/on/yes and 0/off/no
//   NO_COLOR=<anything>          same as CL_COLOR=never (unless CL_COLOR is set explicitly)
//   CL_GUTTER=0                  don't add the "  64 | " line-number gutter
//
// Use CL_COLOR=always when stdout is a pipe you know renders ANSI (e.g. Ninja console pool).
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <string>
#include <vector>

// ---- palette (edit to taste) -------------------------------------------
#define RESET   "\x1b[0m"
#define C_PATH  "\x1b[94m"      // bright blue   : file path
#define C_LOC   "\x1b[95m"      // bright magenta: (line,col)
#define C_ERR   "\x1b[1;91m"    // bold bright red
#define C_WARN  "\x1b[1;93m"    // bold bright yellow
#define C_NOTE  "\x1b[1;96m"    // bold bright cyan
#define C_CODE  "\x1b[4m"       // underline     : C4018 etc. (combined with severity color)
#define C_MSG_E "\x1b[1;97m"    // bold white    : error message text
#define C_MSG_W "\x1b[97m"      // white         : warning/note message text
#define C_CARET "\x1b[1;92m"    // bold bright green: ^~~~ line
#define C_SRC   "\x1b[37m"      // light gray    : source snippet line
#define C_WITH  "\x1b[1;95m"    // bold magenta  : "with" keyword
#define C_BRK   "\x1b[37m"      // light gray    : [ ] brackets and '='
#define C_GUT   "\x1b[38;5;245m" // gray         : "  64 | " gutter
#define C_CMT   "\x1b[38;5;108m" // muted green  : // comments in source snippet
#define C_QUOTE "\x1b[1;38;5;215m" // bold orange: 'quoted' names inside messages
#define C_TNAME "\x1b[96m"      // bright cyan   : template param name (T)
#define C_TVAL  "\x1b[93m"      // bright yellow : template argument

enum Sev { NONE, ERR, WARN, NOTE };

static bool g_gutter = true;

static bool is_caret_line(const std::string& l) {
    bool caret = false;
    for (char c : l) {
        if (c == '^') caret = true;
        else if (c != ' ' && c != '~' && c != '\t' && c != '\r') return false;
    }
    return caret;
}

// Find the EARLIEST ": error" / ": fatal error" / ": warning" / ": note" /
// ": Command line warning" followed by ' ', ':' or end-of-line. Must not be at pos 0.
static bool find_severity(const std::string& l, size_t& pos, size_t& wordStart,
                          size_t& wordEnd, Sev& sev) {
    struct Rule { const char* key; Sev sev; };
    static const Rule rules[] = {
        {": fatal error", ERR}, {": error", ERR},
        {": warning", WARN}, {": note", NOTE},
        {": Command line error", ERR}, {": Command line warning", WARN},
    };
    bool found = false;
    for (const Rule& r : rules) {
        size_t from = 0;
        while (true) {
            size_t p = l.find(r.key, from);
            if (p == std::string::npos) break;
            size_t e = p + std::string(r.key).size();
            bool okEnd = (e >= l.size()) || l[e] == ' ' || l[e] == ':';
            if (p > 0 && okEnd) {
                if (!found || p < pos) {
                    pos = p; wordStart = p + 2; wordEnd = e; sev = r.sev;
                    found = true;
                }
                break;
            }
            from = p + 1;
        }
    }
    return found;
}

static bool is_word(char c) { return std::isalnum((unsigned char)c) != 0 || c == '_'; }

// Message text with 'quoted' parts highlighted (like clang does).
// An apostrophe inside a word ("doesn't") is not treated as a quote.
static std::string colorize_msg(const std::string& s, const char* base) {
    std::string out = base;
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '\'' && (i == 0 || !is_word(s[i - 1]))) {
            size_t j = i + 1;
            while (j < s.size()) {
                if (s[j] == '\'' && (j + 1 >= s.size() || !is_word(s[j + 1]))) break;
                ++j;
            }
            if (j < s.size() && j > i + 1) {
                out += RESET;
                out += C_QUOTE + s.substr(i, j - i + 1) + RESET;
                out += base;
                i = j + 1;
                continue;
            }
        }
        out += s[i++];
    }
    out += RESET;
    return out;
}

// Source snippet line with a "  64 | " gutter; // comments in muted green.
static std::string colorize_snippet(const std::string& l, int lineNo) {
    std::string out;
    if (g_gutter && lineNo > 0)
        out += std::string(C_GUT) + " " + std::to_string(lineNo) + " | " + RESET;
    size_t c = l.find("//");
    if (c == std::string::npos) {
        out += C_SRC + l + RESET;
    } else {
        out += C_SRC + l.substr(0, c) + RESET;
        out += C_CMT + l.substr(c) + RESET;
    }
    return out;
}

// Caret line with a matching blank gutter: "     | ^~~~".
static std::string colorize_caret(const std::string& l, int lineNo) {
    std::string out;
    if (g_gutter && lineNo > 0)
        out += std::string(C_GUT) + " " + std::string(std::to_string(lineNo).size(), ' ') + " | " + RESET;
    out += C_CARET + l + RESET;
    return out;
}

static std::string colorize_diag(const std::string& l, size_t pos, size_t wordStart,
                                 size_t wordEnd, Sev sev, int& lineNo) {
    const char* sc = sev == ERR ? C_ERR : sev == WARN ? C_WARN : C_NOTE;
    const char* mc = sev == ERR ? C_MSG_E : C_MSG_W;

    std::string head = l.substr(0, pos);                  // path(line,col)
    std::string out;
    size_t par = head.rfind('(');
    lineNo = (par != std::string::npos) ? atoi(head.c_str() + par + 1) : 0;
    if (par != std::string::npos && !head.empty() && head.back() == ')') {
        out += C_PATH + head.substr(0, par) + RESET;
        out += C_LOC + head.substr(par) + RESET;
    } else {
        out += C_PATH + head + RESET;
    }
    out += ": ";
    out += sc + l.substr(wordStart, wordEnd - wordStart) + RESET;

    std::string rest = l.substr(wordEnd);                 // " C4018: message"
    size_t colon = rest.find(':');
    bool hasCode = false;
    if (!rest.empty() && rest[0] == ' ' && colon != std::string::npos && colon > 1) {
        std::string code = rest.substr(1, colon - 1);
        hasCode = code.find(' ') == std::string::npos;
        if (hasCode) {
            out += " ";
            out += std::string(sc) + C_CODE + code + RESET;
            out += ":";
            out += colorize_msg(rest.substr(colon + 1), mc);
        }
    }
    if (!hasCode) out += colorize_msg(rest, mc);
    return out;
}

#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif

static std::wstring get_env(const wchar_t* name) {
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (n == 0) return L"";
    std::wstring v(n, L'\0');
    n = GetEnvironmentVariableW(name, v.data(), n);
    v.resize(n);
    return v;
}

static std::wstring lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)std::towlower(c);
    return s;
}

// Decide whether to colorize. outIsConsole: stdout is a real console.
static bool color_enabled(bool outIsConsole) {
    std::wstring cl = lower(get_env(L"CL_COLOR"));
    if (!cl.empty()) {
        if (cl == L"0" || cl == L"never" || cl == L"off" || cl == L"no") return false;
        if (cl == L"1" || cl == L"always" || cl == L"on" || cl == L"yes") return true;
        // "auto" or anything unknown falls through to auto
    } else if (!get_env(L"NO_COLOR").empty()) {
        return false;
    }
    return outIsConsole;
}

int main() {
    // Strip our own executable name from the command line.
    std::wstring cmd = GetCommandLineW();
    size_t i;
    if (!cmd.empty() && cmd[0] == L'"') {
        i = cmd.find(L'"', 1);
        i = (i == std::wstring::npos) ? cmd.size() : i + 1;
    } else {
        i = cmd.find_first_of(L" \t");
        if (i == std::wstring::npos) i = cmd.size();
    }
    cmd = cmd.substr(i);

    size_t s = cmd.find_first_not_of(L" \t");
    if (s == std::wstring::npos) {
        fprintf(stderr,
                "cl_color - colorize MSVC diagnostics\n"
                "usage: cl_color <compiler> [args...]\n"
                "  e.g. cl_color cl /nologo /W4 /FC /diagnostics:caret main.cpp\n"
                "env:   CL_COLOR=auto|always|never, NO_COLOR=1, CL_GUTTER=0\n");
        return 2;
    }
    cmd = cmd.substr(s);

    {
        std::wstring g = lower(get_env(L"CL_GUTTER"));
        if (g == L"0" || g == L"off" || g == L"no" || g == L"never") g_gutter = false;
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        fprintf(stderr, "cl_color: CreatePipe failed (%lu)\n", GetLastError());
        return 126;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    // Job object: if we get killed (e.g. Ninja aborts the build), the child dies too.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl{};
        jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jl, sizeof(jl));
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};

    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED,
                        nullptr, nullptr, &si, &pi)) {
        fprintf(stderr, "cl_color: CreateProcess failed (%lu)\n", GetLastError());
        return 127;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);   // best effort (nested jobs need Win8+)
    ResumeThread(pi.hThread);
    CloseHandle(wr);

    // Read until the child has exited AND the pipe is drained. We do not wait for EOF:
    // a grandchild (e.g. mspdbsrv.exe with /Zi) may inherit the write end and keep it open.
    std::string out;
    char buf[8192];
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;   // all writers gone
        if (avail) {
            DWORD n = 0;
            if (!ReadFile(rd, buf, std::min<DWORD>(avail, sizeof(buf)), &n, nullptr) || !n) break;
            out.append(buf, n);
            continue;
        }
        if (WaitForSingleObject(pi.hProcess, 10) == WAIT_OBJECT_0) {
            if (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail) continue;
            break;
        }
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);

    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD oldMode = 0;
    const bool outIsConsole = GetConsoleMode(hOut, &oldMode) != 0;
    const bool color = color_enabled(outIsConsole);

    std::string result;
    if (!color) {
        result = out;
    } else {
        // Split into lines (remember CRs and whether the last line ended with a newline).
        struct Line { std::string text; bool cr; bool nl; };
        std::vector<Line> lines;
        size_t start = 0;
        while (start < out.size()) {
            size_t nl = out.find('\n', start);
            size_t end = (nl == std::string::npos) ? out.size() : nl;
            bool cr = end > start && out[end - 1] == '\r';
            lines.push_back({out.substr(start, (cr ? end - 1 : end) - start), cr, nl != std::string::npos});
            start = (nl == std::string::npos) ? out.size() : nl + 1;
        }

        result.reserve(out.size() * 2 + 256);
        bool afterDiag = false;           // a snippet may follow (confirmed by caret lookahead)
        bool inWith = false;              // inside a "with [ T=... ]" block
        int curLine = 0;                  // line number of the last diagnostic (for the gutter)

        for (size_t k = 0; k < lines.size(); ++k) {
            const std::string& line = lines[k].text;
            size_t pos = 0, ws = 0, we = 0; Sev sev = NONE;

            // Never touch /showIncludes lines (Ninja parses them) or lines that
            // already contain ANSI escapes (e.g. clang-cl with its own colors).
            bool skip = line.compare(0, 20, "Note: including file") == 0 ||
                        line.find('\x1b') != std::string::npos;

            size_t t0 = line.find_first_not_of(" \t");
            std::string trimmed = (t0 == std::string::npos) ? "" : line.substr(t0);
            std::string indent = (t0 == std::string::npos) ? line : line.substr(0, t0);

            // A "with" block only continues over indented lines; anything else ends it.
            if (inWith && (line.empty() || (line[0] != ' ' && line[0] != '\t'))) inWith = false;

            // Snippet candidate: only if the very next line is a caret line.
            bool nextIsCaret = (k + 1 < lines.size()) && is_caret_line(lines[k + 1].text);

            if (skip) {
                result += line;
                afterDiag = false;
            } else if (trimmed == "with") {
                result += indent + C_WITH + trimmed + RESET;
                inWith = true;
                afterDiag = false;
            } else if (inWith && (trimmed == "[" || trimmed == "]")) {
                result += indent + C_BRK + trimmed + RESET;
                if (trimmed == "]") { inWith = false; afterDiag = true; }
            } else if (inWith) {
                // "T=NoAdditionOperator" -> name cyan, '=' gray, value yellow
                size_t eq = trimmed.find('=');
                if (eq != std::string::npos) {
                    result += indent + C_TNAME + trimmed.substr(0, eq) + RESET +
                              C_BRK + "=" + RESET +
                              C_TVAL + trimmed.substr(eq + 1) + RESET;
                } else {
                    result += indent + C_TVAL + trimmed + RESET;
                }
            } else if (find_severity(line, pos, ws, we, sev)) {
                result += colorize_diag(line, pos, ws, we, sev, curLine);
                afterDiag = true;
            } else if (is_caret_line(line)) {
                result += colorize_caret(line, afterDiag || curLine ? curLine : 0);
                afterDiag = false;
                curLine = 0;
            } else if (afterDiag && !line.empty() && nextIsCaret) {
                result += colorize_snippet(line, curLine);
                afterDiag = false;
            } else {
                result += line;
                // keep afterDiag across "with" preamble lines; clear on ordinary text
                if (!line.empty()) afterDiag = false;
            }
            if (lines[k].cr) result += '\r';
            if (lines[k].nl) result += '\n';
        }
    }

    // If we print straight to a console, make sure it understands ANSI.
    bool modeChanged = false;
    if (color && outIsConsole)
        modeChanged = SetConsoleMode(hOut, oldMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
    size_t off = 0;
    while (off < result.size()) {
        DWORD w = 0;
        if (!WriteFile(hOut, result.data() + off, (DWORD)(result.size() - off), &w, nullptr) || !w) break;
        off += w;
    }
    if (modeChanged) SetConsoleMode(hOut, oldMode);

    // Normal exit: drop the kill-on-close flag so helpers like mspdbsrv.exe (shared by
    // parallel compiles) are NOT killed when we close the job handle.
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl{};
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jl, sizeof(jl));
        CloseHandle(job);
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(rd);
    return (int)code;
}
