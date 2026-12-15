#pragma once

#include "Auth.hpp"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// Logs in through greetd instead of unlocking (--greeter). It is the greeter that greetd starts, so greetd checks the
// password and starts the session once the greeter's compositor has exited.
class CGreetd : public IAuthImplementation {
  public:
    CGreetd();
    virtual ~CGreetd();

    // Takes the place of PAM, $PAMFAIL, $PAMPROMPT and the input field work the same
    virtual eAuthImplementations getImplType() {
        return AUTH_IMPL_PAM;
    }
    virtual void                       init();
    virtual void                       handleInput(const std::string& input);
    virtual bool                       checkWaiting();
    virtual std::optional<std::string> getLastFailText();
    virtual std::optional<std::string> getLastPrompt();
    virtual void                       terminate();

    // Main thread only
    void        selectUser(int offset);
    void        selectSession(int offset);
    // "greeter:user" and "greeter:session". Returns false for anything else.
    bool        handleCommand(const std::string& command);

    std::string userName();
    std::string userDescription();
    std::string sessionName();

  private:
    struct SUser {
        std::string name;
        std::string description;
    };

    struct SSession {
        std::string name;
        std::string exec;
        std::string desktopNames;
    };

    using Message = std::map<std::string, std::string>;

    void                       loadUsers();
    void                       loadSessions();
    void                       loadState();
    void                       saveState(const SUser& user, const SSession& session);

    bool                       login(std::string input);
    std::optional<std::string> waitForInput();
    std::optional<Message>     request(int fd, const std::string& json);
    void                       setFailText(const std::string& text);
    void                       setPrompt(const std::string& text);

    std::vector<SUser>         m_users;
    std::vector<SSession>      m_sessions;
    size_t                     m_user    = 0;
    size_t                     m_session = 0;

    std::thread                m_thread;
    std::mutex                 m_mutex;
    std::condition_variable    m_inputSubmitted;
    std::optional<std::string> m_input;
    std::string                m_failText;
    std::string                m_prompt;
    std::atomic_bool           m_busy          = false;
    std::atomic_bool           m_loggingIn     = false;
    std::atomic_bool           m_terminate     = false;
};

// Only set in a greeter
inline CGreetd* g_pGreetd = nullptr;
