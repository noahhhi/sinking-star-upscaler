#pragma once

#include <atomic>
#include <string>
#include <thread>
#include <windows.h>

namespace ss {

class IpcServer {
public:
    static IpcServer& Instance() {
        static IpcServer inst;
        return inst;
    }

    void Start();
    void Stop();

private:
    void ServerThread();
    std::string HandleRequest(const std::string& reqLine);

    std::atomic<bool> running_{false};
    std::thread thread_;
};

} // namespace ss
