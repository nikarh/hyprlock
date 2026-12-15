#include "Greetd.hpp"
#include "../config/ConfigManager.hpp"
#include "../core/hyprlock.hpp"
#include "../helpers/Log.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// Out is a std::string or a CSecret
static void appendJsonString(auto& out, std::string_view in) {
    out.append("\"");
    for (const char c : in) {
        if (c == '"' || c == '\\')
            out.append("\\");
        if ((unsigned char)c < 0x20)
            out.append(std::format("\\u{:04x}", c));
        else
            out.append(std::string_view{&c, 1});
    }
    out.append("\"");
}

static std::string jsonString(std::string_view in) {
    std::string out;
    appendJsonString(out, in);
    return out;
}

static void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80)
        out += (char)cp;
    else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

// greetd only answers with flat objects of strings
static std::optional<std::map<std::string, std::string>> parseObject(std::string_view in) {
    std::map<std::string, std::string> result;
    std::vector<std::string>           strings;

    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '"')
            continue;

        std::string str;
        for (++i; i < in.size() && in[i] != '"'; ++i) {
            if (in[i] != '\\') {
                str += in[i];
                continue;
            }
            if (++i >= in.size())
                return std::nullopt;
            switch (in[i]) {
                case 'n': str += '\n'; break;
                case 't': str += '\t'; break;
                case 'r': str += '\r'; break;
                case 'b': str += '\b'; break;
                case 'f': str += '\f'; break;
                case 'u': {
                    if (i + 4 >= in.size())
                        return std::nullopt;
                    appendUtf8(str, std::strtoul(std::string{in.substr(i + 1, 4)}.c_str(), nullptr, 16));
                    i += 4;
                } break;
                default: str += in[i];
            }
        }
        if (i >= in.size())
            return std::nullopt;
        strings.emplace_back(std::move(str));
    }

    if (strings.size() % 2 != 0)
        return std::nullopt;

    for (size_t i = 0; i < strings.size(); i += 2) {
        result[strings[i]] = strings[i + 1];
    }
    return result;
}

static bool sendAll(int fd, const void* data, size_t len) {
    for (size_t done = 0; done < len;) {
        const auto N = send(fd, (const char*)data + done, len - done, MSG_NOSIGNAL);
        if (N < 0 && errno == EINTR)
            continue;
        if (N <= 0)
            return false;
        done += N;
    }
    return true;
}

static bool recvAll(int fd, void* data, size_t len) {
    for (size_t done = 0; done < len;) {
        const auto N = recv(fd, (char*)data + done, len - done, 0);
        if (N < 0 && errno == EINTR)
            continue;
        if (N <= 0)
            return false;
        done += N;
    }
    return true;
}

static int connectToGreetd() {
    const auto PATH = getenv("GREETD_SOCK");
    if (!PATH)
        return -1;

    sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(PATH) >= sizeof(addr.sun_path))
        return -1;
    strcpy(addr.sun_path, PATH);

    const int FD = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (FD < 0)
        return -1;

    if (connect(FD, (sockaddr*)&addr, sizeof(addr)) != 0) {
        close(FD);
        return -1;
    }
    return FD;
}

CGreetd::CGreetd() {
    loadUsers();
    loadSessions();
    loadState();
    g_pGreetd = this;
}

CGreetd::~CGreetd() {
    terminate();
    g_pGreetd = nullptr;
}

void CGreetd::loadUsers() {
    setpwent();
    while (const auto PW = getpwent()) {
        const std::string_view SHELL = PW->pw_shell ? PW->pw_shell : "";
        if (PW->pw_uid < 1000 || PW->pw_uid >= 60000 || SHELL.ends_with("/nologin") || SHELL.ends_with("/false"))
            continue;

        std::string gecos = PW->pw_gecos ? PW->pw_gecos : "";
        gecos             = gecos.substr(0, gecos.find(','));
        m_users.emplace_back(SUser{.name = PW->pw_name, .description = gecos.empty() ? PW->pw_name : gecos});
    }
    endpwent();
}

void CGreetd::loadSessions() {
    for (const auto& dir : {"/usr/local/share/wayland-sessions", "/usr/share/wayland-sessions"}) {
        std::error_code                    ec;
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (entry.path().extension() == ".desktop")
                files.emplace_back(entry.path());
        }
        std::ranges::sort(files);

        for (const auto& path : files) {
            std::ifstream file(path);
            SSession      session;
            bool          inEntry = false, hidden = false;
            for (std::string line; std::getline(file, line);) {
                if (line.starts_with('['))
                    inEntry = line == "[Desktop Entry]";
                else if (!inEntry)
                    continue;
                else if (line.starts_with("Name="))
                    session.name = line.substr(5);
                else if (line.starts_with("Exec="))
                    session.exec = line.substr(5);
                else if (line.starts_with("DesktopNames="))
                    session.desktopNames = line.substr(13);
                else if (line == "Hidden=true" || line == "NoDisplay=true")
                    hidden = true;
            }
            if (!hidden && !session.name.empty() && !session.exec.empty())
                m_sessions.emplace_back(std::move(session));
        }
    }
}

static std::string stateFile() {
    static const auto STATEFILE = g_pConfigManager->getValue<Hyprlang::STRING>("greeter:state_file");
    return *STATEFILE;
}

void CGreetd::loadState() {
    std::ifstream file(stateFile());
    std::string   user, session;
    std::getline(file, user);
    std::getline(file, session);

    if (const auto IT = std::ranges::find(m_users, user, &SUser::name); IT != m_users.end())
        m_user = IT - m_users.begin();
    if (const auto IT = std::ranges::find(m_sessions, session, &SSession::name); IT != m_sessions.end())
        m_session = IT - m_sessions.begin();
}

void CGreetd::saveState(const SUser& user, const SSession& session) {
    std::ofstream file(stateFile(), std::ios::trunc);
    file << user.name << '\n' << session.name << '\n';
    if (!file.flush())
        Log::logger->log(Log::WARN, "greetd: could not remember the user and session in {}", stateFile());
}

void CGreetd::init() {
    if (m_users.empty() || m_sessions.empty()) {
        Log::logger->log(Log::CRIT, "greetd: no {} to log in with", m_users.empty() ? "user" : "session");
        setFailText(m_users.empty() ? "No user to log in" : "No session to start");
    }

    m_thread = std::thread([this]() {
        while (true) {
            auto input = waitForInput();
            if (!input)
                return;

            m_loggingIn         = true;
            const bool LOGGEDIN = login(std::move(*input));
            m_loggingIn         = false;

            if (m_terminate)
                return;

            setPrompt("");
            if (LOGGEDIN) {
                // Stays busy, there is nothing left to type
                g_pHyprlock->addTimer(std::chrono::milliseconds(0), [](ASP<CTimer> self, void* data) { g_pHyprlock->finishGreeter(); }, nullptr);
                return;
            }

            std::string failText;
            {
                std::lock_guard<std::mutex> lg(m_mutex);
                failText = m_failText;
            }
            m_busy = false;
            g_pAuth->enqueueFail(failText, AUTH_IMPL_PAM);
        }
    });
}

bool CGreetd::login(CSecret input) {
    if (m_users.empty() || m_sessions.empty())
        return false;

    // Only changed while not busy
    const auto USER    = m_users[m_user];
    const auto SESSION = m_sessions[m_session];

    setFailText("");

    const int FD = connectToGreetd();
    if (FD < 0) {
        Log::logger->log(Log::ERR, "greetd: can't connect, {}", strerror(errno));
        setFailText("Can't reach greetd");
        return false;
    }

    bool ok = false, inputUsed = false;
    auto reply = request(FD, std::format(R"({{"type":"create_session","username":{}}})", jsonString(USER.name)));

    while (reply && (*reply)["type"] == "auth_message") {
        const auto TYPE = (*reply)["auth_message_type"];
        const auto TEXT = (*reply)["auth_message"];

        if (TYPE != "secret" && TYPE != "visible") {
            Log::logger->log(Log::INFO, "greetd: {}", TEXT);
            // Such as faillock's "left to unlock" or an account that is about to expire
            setFailText(TEXT);
            setPrompt(TEXT);
            reply = request(FD, R"({"type":"post_auth_message_response"})");
            continue;
        }

        if (inputUsed) {
            setPrompt(TEXT);
            m_busy        = false;
            auto newInput = waitForInput();
            if (!newInput)
                break;
            input = std::move(*newInput);
        }

        inputUsed = true;

        CSecret answer{R"({"type":"post_auth_message_response","response":)"};
        appendJsonString(answer, input.view());
        answer.append("}");
        input.clear();
        reply = request(FD, answer.view());
    }

    if (reply && (*reply)["type"] == "success") {
        std::string desktop = SESSION.desktopNames;
        while (desktop.ends_with(';'))
            desktop.pop_back();
        std::ranges::replace(desktop, ';', ':');

        std::string env = jsonString("XDG_SESSION_TYPE=wayland");
        if (!desktop.empty())
            env += "," + jsonString("XDG_CURRENT_DESKTOP=" + desktop) + "," + jsonString("XDG_SESSION_DESKTOP=" + desktop.substr(0, desktop.find(':')));

        reply = request(FD, std::format(R"({{"type":"start_session","cmd":[{}],"env":[{}]}})", jsonString(SESSION.exec), env));
        ok    = reply && (*reply)["type"] == "success";
        if (ok) {
            Log::logger->log(Log::INFO, "greetd: logged in, starting {}", SESSION.name);
            saveState(USER, SESSION);
        }
    }

    if (!ok) {
        const bool WRONGPASSWORD = reply && (*reply)["error_type"] == "auth_error";
        Log::logger->log(Log::ERR, "greetd: login failed: {}", reply ? (*reply)["description"] : "no answer");
        {
            std::lock_guard<std::mutex> lg(m_mutex);
            if (m_failText.empty())
                m_failText = WRONGPASSWORD ? "Authentication failed" : (reply ? (*reply)["description"] : "greetd does not answer");
        }
        // The next attempt needs a new session
        if (reply)
            request(FD, R"({"type":"cancel_session"})");
    }

    close(FD);
    return ok;
}

std::optional<CGreetd::Message> CGreetd::request(int fd, std::string_view json) {
    uint32_t len = json.size();
    if (!sendAll(fd, &len, sizeof(len)) || !sendAll(fd, json.data(), len) || !recvAll(fd, &len, sizeof(len)) || len > 1 << 20)
        return std::nullopt;

    std::string answer(len, '\0');
    if (!recvAll(fd, answer.data(), len))
        return std::nullopt;

    return parseObject(answer);
}

std::optional<CSecret> CGreetd::waitForInput() {
    std::unique_lock<std::mutex> lk(m_mutex);
    m_inputSubmitted.wait(lk, [this] { return m_input.has_value() || m_terminate; });
    if (m_terminate)
        return std::nullopt;

    auto input = std::move(m_input);
    m_input.reset();
    return input;
}

void CGreetd::handleInput(const CSecret& input) {
    std::lock_guard<std::mutex> lg(m_mutex);
    if (m_busy)
        return;

    m_busy  = true;
    m_input = input;
    m_inputSubmitted.notify_all();
}

bool CGreetd::checkWaiting() {
    return m_busy;
}

void CGreetd::setFailText(const std::string& text) {
    std::lock_guard<std::mutex> lg(m_mutex);
    m_failText = text;
}

void CGreetd::setPrompt(const std::string& text) {
    {
        std::lock_guard<std::mutex> lg(m_mutex);
        m_prompt = text;
    }
    g_pHyprlock->enqueueForceUpdateTimers();
}

std::optional<std::string> CGreetd::getLastFailText() {
    std::lock_guard<std::mutex> lg(m_mutex);
    return m_failText.empty() ? std::nullopt : std::optional(m_failText);
}

std::optional<std::string> CGreetd::getLastPrompt() {
    std::lock_guard<std::mutex> lg(m_mutex);
    return m_prompt.empty() ? std::nullopt : std::optional(m_prompt);
}

void CGreetd::terminate() {
    {
        std::lock_guard<std::mutex> lg(m_mutex);
        m_terminate = true;
    }
    m_inputSubmitted.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}

void CGreetd::selectUser(int offset) {
    if (m_busy || m_loggingIn || m_users.size() < 2)
        return;
    m_user = (m_user + m_users.size() + offset) % m_users.size();
    g_pHyprlock->clearPasswordBuffer();
    g_pHyprlock->enqueueForceUpdateTimers();
}

void CGreetd::selectSession(int offset) {
    if (m_busy || m_loggingIn || m_sessions.size() < 2)
        return;
    m_session = (m_session + m_sessions.size() + offset) % m_sessions.size();
    g_pHyprlock->enqueueForceUpdateTimers();
}

bool CGreetd::handleCommand(const std::string& command) {
    if (command == "greeter:user")
        selectUser(1);
    else if (command == "greeter:session")
        selectSession(1);
    else
        return false;
    return true;
}

std::string CGreetd::userName() {
    return m_users.empty() ? "" : m_users[m_user].name;
}

std::string CGreetd::userDescription() {
    return m_users.empty() ? "" : m_users[m_user].description;
}

std::string CGreetd::sessionName() {
    return m_sessions.empty() ? "" : m_sessions[m_session].name;
}
