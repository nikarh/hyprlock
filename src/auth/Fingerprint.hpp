#pragma once

#include "Auth.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <sdbus-c++/sdbus-c++.h>

class CFingerprint : public IAuthImplementation {
  public:
    CFingerprint();

    virtual ~CFingerprint();
    virtual eAuthImplementations getImplType() {
        return AUTH_IMPL_FINGERPRINT;
    }
    virtual void                       init();
    virtual void                       handleInput(const CSecret& input);
    virtual bool                       checkWaiting();
    virtual std::optional<std::string> getLastFailText();
    virtual std::optional<std::string> getLastPrompt();
    virtual void                       terminate();

  private:
    struct SDBUSState {
        std::unique_ptr<sdbus::IProxy> manager;
        std::unique_ptr<sdbus::IProxy> device;

        bool                           abort        = false;
        bool                           done         = false;
        int                            retries      = 0;
        int                            claimRetries = 0;
        bool                           sleeping     = false;
        bool                           verifying    = false;
        unsigned                       request      = 0;
    } m_sDBUSState;

    std::string m_sFingerprintReady;
    std::string m_sFingerprintPresent;

    std::string m_sPrompt{""};
    std::string m_sFailureReason{""};

    void        handleVerifyStatus(const std::string& result, const bool done);

    void        restart();
    void        requestDevice();
    void        createDeviceProxy(const sdbus::ObjectPath& path);
    void        claimDevice();
    void        startVerify(bool isRetry = false);
    void        stopVerify(const std::function<void()>& onStopped = nullptr);
    bool        releaseDevice();
};
