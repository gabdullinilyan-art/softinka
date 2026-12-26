#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "loader/backend.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace loader {
namespace {

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

std::wstring widen(std::string_view input) {
    if (input.empty()) return {};
    const int required = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        input.data(), static_cast<int>(input.size()), nullptr, 0);
    if (required <= 0) throw std::runtime_error("Invalid UTF-8 from loader backend");
    std::wstring output(static_cast<std::size_t>(required), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(),
            static_cast<int>(input.size()), output.data(), required) != required)
        throw std::runtime_error("Cannot decode loader backend output");
    return output;
}

void append_utf8(std::string& output, unsigned codepoint) {
    if (codepoint <= 0x7f) output.push_back(static_cast<char>(codepoint));
    else if (codepoint <= 0x7ff) {
        output.push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else if (codepoint <= 0xffff) {
        output.push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else if (codepoint <= 0x10ffff) {
        output.push_back(static_cast<char>(0xf0 | (codepoint >> 18)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else throw std::runtime_error("Invalid Unicode escape in backend JSON");
}

struct Json {
    enum class Kind { Null, Boolean, Number, String, Array, Object } kind = Kind::Null;
    bool boolean = false;
    std::int64_t number = 0;
    std::string string;
    std::vector<Json> array;
    std::map<std::string, Json> object;
    const Json& at(std::string_view key) const {
        static const Json empty;
        const auto found = object.find(std::string(key));
        return found == object.end() ? empty : found->second;
    }
    bool truth() const { return kind == Kind::Boolean && boolean; }
    std::wstring text() const { return kind == Kind::String ? widen(string) : L""; }
    std::uint32_t pid() const {
        return kind == Kind::Number && number > 0 && number <= UINT32_MAX ?
            static_cast<std::uint32_t>(number) : 0;
    }
};

class JsonReader {
    std::string_view source_;
    std::size_t cursor_ = 0;
    void space() {
        while (cursor_ < source_.size() &&
               std::isspace(static_cast<unsigned char>(source_[cursor_]))) ++cursor_;
    }
    char take() {
        if (cursor_ >= source_.size()) throw std::runtime_error("Truncated backend JSON");
        return source_[cursor_++];
    }
    void expect(char c) {
        space();
        if (take() != c) throw std::runtime_error("Malformed backend JSON");
    }
    unsigned hex4() {
        unsigned value = 0;
        for (int n = 0; n < 4; ++n) {
            const char c = take();
            value <<= 4;
            if (c >= '0' && c <= '9') value += unsigned(c - '0');
            else if (c >= 'a' && c <= 'f') value += unsigned(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value += unsigned(c - 'A' + 10);
            else throw std::runtime_error("Invalid Unicode escape in backend JSON");
        }
        return value;
    }
    std::string parse_string() {
        expect('"');
        std::string result;
        for (;;) {
            const char c = take();
            if (c == '"') return result;
            if (static_cast<unsigned char>(c) < 0x20)
                throw std::runtime_error("Invalid control character in backend JSON");
            if (c != '\\') { result.push_back(c); continue; }
            switch (take()) {
            case '"': result.push_back('"'); break;
            case '\\': result.push_back('\\'); break;
            case '/': result.push_back('/'); break;
            case 'b': result.push_back('\b'); break;
            case 'f': result.push_back('\f'); break;
            case 'n': result.push_back('\n'); break;
            case 'r': result.push_back('\r'); break;
            case 't': result.push_back('\t'); break;
            case 'u': {
                unsigned cp = hex4();
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    if (take() != '\\' || take() != 'u')
                        throw std::runtime_error("Invalid JSON surrogate pair");
                    const unsigned low = hex4();
                    if (low < 0xdc00 || low > 0xdfff)
                        throw std::runtime_error("Invalid JSON surrogate pair");
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                } else if (cp >= 0xdc00 && cp <= 0xdfff)
                    throw std::runtime_error("Invalid JSON surrogate pair");
                append_utf8(result, cp);
                break;
            }
            default: throw std::runtime_error("Invalid JSON string escape");
            }
        }
    }
    Json parse_value(int depth) {
        if (depth > 64) throw std::runtime_error("Backend JSON nested too deeply");
        space();
        const char c = take();
        Json out;
        if (c == '{') {
            out.kind = Json::Kind::Object;
            space();
            if (cursor_ < source_.size() && source_[cursor_] == '}') { ++cursor_; return out; }
            for (;;) {
                space();
                const std::string key = parse_string();
                expect(':');
                out.object.emplace(key, parse_value(depth + 1));
                space();
                const char delimiter = take();
                if (delimiter == '}') return out;
                if (delimiter != ',') throw std::runtime_error("Malformed backend JSON object");
            }
        }
        if (c == '[') {
            out.kind = Json::Kind::Array;
            space();
            if (cursor_ < source_.size() && source_[cursor_] == ']') { ++cursor_; return out; }
            for (;;) {
                out.array.push_back(parse_value(depth + 1));
                space();
                const char delimiter = take();
                if (delimiter == ']') return out;
                if (delimiter != ',') throw std::runtime_error("Malformed backend JSON array");
            }
        }
        if (c == '"') {
            --cursor_;
            out.kind = Json::Kind::String;
            out.string = parse_string();
            return out;
        }
        const auto literal = [this, c](std::string_view remaining) {
            if (remaining.empty() || c != remaining.front() ||
                source_.substr(cursor_, remaining.size() - 1) != remaining.substr(1))
                throw std::runtime_error("Malformed backend JSON literal");
            cursor_ += remaining.size() - 1;
        };
        if (c == 't') { literal("true"); out.kind = Json::Kind::Boolean; out.boolean = true; return out; }
        if (c == 'f') { literal("false"); out.kind = Json::Kind::Boolean; return out; }
        if (c == 'n') { literal("null"); return out; }
        if (c == '-' || (c >= '0' && c <= '9')) {
            out.kind = Json::Kind::Number;
            const std::size_t begin = cursor_ - 1;
            while (cursor_ < source_.size() &&
                   (std::isdigit(static_cast<unsigned char>(source_[cursor_])) ||
                    source_[cursor_] == '.' || source_[cursor_] == 'e' ||
                    source_[cursor_] == 'E' || source_[cursor_] == '+' ||
                    source_[cursor_] == '-')) ++cursor_;
            const std::string number(source_.substr(begin, cursor_ - begin));
            try { out.number = std::stoll(number); }
            catch (const std::exception&) { out.number = 0; }
            return out;
        }
        throw std::runtime_error("Unexpected backend JSON value");
    }
public:
    explicit JsonReader(std::string_view source) : source_(source) {}
    Json parse() {
        Json value = parse_value(0);
        space();
        if (cursor_ != source_.size()) throw std::runtime_error("Trailing backend output");
        return value;
    }
};

std::filesystem::path find_project_root() {
    std::wstring module(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, module.data(),
                                            static_cast<DWORD>(module.size()));
    if (!length || length >= module.size())
        throw std::runtime_error("Cannot locate loader executable");
    module.resize(length);
    std::filesystem::path directory = std::filesystem::path(module).parent_path();
    for (int n = 0; n < 8; ++n) {
        if (std::filesystem::is_regular_file(directory / L"loader" / L"backend.py") &&
            std::filesystem::is_regular_file(directory / L"CMakeLists.txt")) return directory;
        const auto parent = directory.parent_path();
        if (parent == directory) break;
        directory = parent;
    }
    throw std::runtime_error("loader/backend.py and project sources were not found beside this build");
}

std::wstring quote_arg(std::wstring_view input) {
    std::wstring output = L"\"";
    std::size_t slash_count = 0;
    for (const wchar_t c : input) {
        if (c == L'\\') { ++slash_count; continue; }
        if (c == L'"') {
            output.append(slash_count * 2 + 1, L'\\');
            output.push_back(L'"');
            slash_count = 0;
            continue;
        }
        output.append(slash_count, L'\\');
        slash_count = 0;
        output.push_back(c);
    }
    output.append(slash_count * 2, L'\\');
    output.push_back(L'"');
    return output;
}

struct ProcessOutput { DWORD exit_code = 0; std::string output; };

ProcessOutput run_backend(const std::vector<std::wstring>& args, DWORD timeout_ms) {
    const auto root = find_project_root();
    const auto script = root / L"loader" / L"backend.py";
    std::wstring command = quote_arg(L"python") + L" " + quote_arg(script.wstring());
    for (const auto& arg : args) command += L" " + quote_arg(arg);
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    HANDLE raw_read = nullptr, raw_write = nullptr;
    if (!CreatePipe(&raw_read, &raw_write, &attributes, 0))
        throw std::runtime_error("Cannot create loader backend pipe");
    Handle read(raw_read), write(raw_write);
    if (!SetHandleInformation(read.value, HANDLE_FLAG_INHERIT, 0))
        throw std::runtime_error("Cannot protect loader backend pipe");
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write.value;
    startup.hStdError = write.value;
    PROCESS_INFORMATION process{};
    std::wstring mutable_command = command;
    if (!CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, root.c_str(), &startup, &process))
        throw std::runtime_error("Cannot start python for loader backend");
    Handle child_process(process.hProcess), child_thread(process.hThread);
    CloseHandle(write.value);
    write.value = nullptr;
    ProcessOutput result;
    const ULONGLONG deadline = timeout_ms == INFINITE ? 0 : GetTickCount64() + timeout_ms;
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(read.value, nullptr, 0, nullptr, &available, nullptr))
            throw std::runtime_error("Cannot read loader backend output");
        if (available) {
            char buffer[8192];
            DWORD amount = 0;
            if (!ReadFile(read.value, buffer, std::min<DWORD>(available, sizeof(buffer)),
                          &amount, nullptr))
                throw std::runtime_error("Cannot read loader backend output");
            result.output.append(buffer, amount);
            if (result.output.size() > 4 * 1024 * 1024)
                throw std::runtime_error("Loader backend output exceeded 4 MiB");
            continue;
        }
        if (WaitForSingleObject(child_process.value, 25) == WAIT_OBJECT_0) break;
        if (timeout_ms != INFINITE && GetTickCount64() >= deadline) {
            TerminateProcess(child_process.value, ERROR_TIMEOUT);
            WaitForSingleObject(child_process.value, 5000);
            throw std::runtime_error("Loader backend timed out");
        }
    }
    for (;;) {
        char buffer[8192];
        DWORD amount = 0;
        if (!ReadFile(read.value, buffer, sizeof(buffer), &amount, nullptr) || !amount) break;
        result.output.append(buffer, amount);
    }
    if (!GetExitCodeProcess(child_process.value, &result.exit_code))
        throw std::runtime_error("Cannot read loader backend exit code");
    return result;
}

Json call(const std::vector<std::wstring>& args, DWORD timeout_ms) {
    const ProcessOutput response = run_backend(args, timeout_ms);
    try { return JsonReader(response.output).parse(); }
    catch (const std::exception&) {
        if (response.output.empty()) throw std::runtime_error("Loader backend produced no output");
        throw std::runtime_error("Loader backend returned invalid data: " +
                                 response.output.substr(0, 500));
    }
}

std::wstring first_blocker(const Json& result) {
    const Json& blockers = result.at("blockers");
    if (blockers.array.empty()) return L"";
    const std::string code = blockers.array.front().at("code").string;
    if (code == "host_already_loaded" || code == "guest_already_loaded")
        return L"Перезапусти BlueStacks";
    if (code == "host_missing") return L"BlueStacks не запущен";
    if (code == "game_missing") return L"Игра не запущена";
    if (code == "host_ambiguous") return L"Несколько HD-Player";
    if (code == "game_not_ready") return L"Игра ещё загружается";
    if (code == "artifact_dll") return L"DLL не найдена";
    if (code == "artifact_helper") return L"ARM64 файл не найден";
    return blockers.array.front().at("message").text();
}

std::wstring filename(const Json& artifact) {
    const std::wstring path = artifact.at("path").text();
    return path.empty() ? L"" : std::filesystem::path(path).filename().wstring();
}

std::wstring result_error(const Json& result, std::wstring_view fallback) {
    const std::wstring error = result.at("error").text();
    if (!error.empty()) return error;
    const std::wstring blocker = first_blocker(result);
    return blocker.empty() ? std::wstring(fallback) : blocker;
}

} // namespace

Status refresh_status() {
    const Json result = call({L"status"}, 30000);
    if (!result.at("ok").truth())
        throw std::runtime_error("Cannot inspect current BlueStacks state");
    Status status;
    status.ready = result.at("ready").truth();
    const Json& host = result.at("host");
    const Json& game = result.at("game");
    const Json& artifacts = result.at("artifacts");
    const Json& dll = artifacts.at("dll");
    const Json& helper = artifacts.at("helper");
    status.host_pid = host.at("pid").pid();
    status.host_running = status.host_pid != 0;
    status.game_running = game.at("pid").pid() != 0;
    status.helper_present = helper.at("valid").truth();
    status.dll_path = dll.at("path").text();
    status.helper_path = helper.at("path").text();
    status.module_loaded = !host.at("so2_modules").array.empty() ||
                           !game.at("helper_mappings").array.empty();
    status.host_label = status.host_running ? L"BlueStacks запущен" : L"Не найден";
    status.game_label = status.game_running ? L"Игра запущена" : L"Не найдена";
    status.helper_label = status.helper_present ? L"Файл готов" : L"Файл не найден";
    status.module_label = status.module_loaded ? L"Модуль уже загружен" : L"Нет активного модуля";
    status.blocker_label = first_blocker(result);
    status.version = filename(dll) + L"  /  " + filename(helper);
    return status;
}

Result build() {
    const Json result = call({L"build"}, 660000);
    if (!result.at("built").truth())
        return {false, L"Сборка: " + result_error(result, L"не удалась")};
    const Json& artifacts = result.at("artifacts");
    return {true, L"Обновлены " + filename(artifacts.at("dll")) + L" и " +
                  filename(artifacts.at("helper"))};
}

Result install(const std::wstring& dll_path, const std::wstring& helper_path) {
    if (dll_path.empty() || helper_path.empty())
        return {false, L"Выбери Windows DLL и ARM64 helper"};
    // Let the backend finish its guarded install and release the mutex itself.
    // Killing only this parent could leave the ARM child installer running.
    const Json result = call({L"install", L"--dll", dll_path,
                              L"--helper", helper_path}, INFINITE);
    if (!result.at("installed").truth()) {
        const std::wstring details = result.at("status").kind == Json::Kind::Object ?
            first_blocker(result.at("status")) : L"";
        return {false, details.empty() ? result_error(result, L"установка не удалась") : details};
    }
    return {true, L"Установлено: BlueStacks PID " +
                  std::to_wstring(result.at("host_pid").pid()) + L", игра PID " +
                  std::to_wstring(result.at("game_pid").pid())};
}

} // namespace loader
