// 同机动态发现：Unix 域套接字。不引入 mDNS。

#pragma once

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_set>

namespace keel::net {

class UdsRegistry {
public:
    ~UdsRegistry() { Stop(); }

    bool Listen(const std::string& path, std::string* error) {
        Stop();
        path_ = path;
        ::unlink(path.c_str());
        fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd_ < 0) {
            if (error) *error = "socket 失败";
            return false;
        }
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (path.size() >= sizeof addr.sun_path) {
            if (error) *error = "路径太长";
            return false;
        }
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
            ::listen(fd_, 4) != 0) {
            if (error) *error = "bind 失败";
            return false;
        }
        stop_.store(false);
        thread_ = std::thread([this] { AcceptLoop(); });
        return true;
    }

    void Stop() {
        stop_.store(true);
        if (fd_ >= 0) {
            ::shutdown(fd_, SHUT_RDWR);
            ::close(fd_);
            fd_ = -1;
        }
        if (thread_.joinable()) thread_.join();
        if (!path_.empty()) ::unlink(path_.c_str());
    }

    static bool Register(const std::string& path, const std::string& name) {
        return Exchange(path, "REG " + name) == "OK";
    }

    static bool Find(const std::string& path, const std::string& name) {
        return Exchange(path, "FIND " + name) == "OK";
    }

private:
    static std::string Exchange(const std::string& path, const std::string& line) {
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return {};
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (path.size() >= sizeof addr.sun_path) {
            ::close(fd);
            return {};
        }
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
            ::close(fd);
            return {};
        }
        const std::string msg = line + "\n";
        if (::send(fd, msg.data(), msg.size(), 0) < 0) {
            ::close(fd);
            return {};
        }
        char buf[16] = {};
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        ::close(fd);
        if (n < 2) return {};
        return std::string(buf, static_cast<size_t>(n) >= 2 ? 2 : static_cast<size_t>(n));
    }

    void AcceptLoop() {
        while (!stop_.load()) {
            const int client = ::accept(fd_, nullptr, nullptr);
            if (client < 0) continue;
            char buf[256] = {};
            const ssize_t n = ::recv(client, buf, sizeof buf - 1, 0);
            std::string answer = "NO\n";
            if (n > 4) {
                const std::string line(buf, static_cast<size_t>(n));
                if (line.compare(0, 4, "REG ") == 0) {
                    const std::string name = line.substr(4, line.find('\n') - 4);
                    names_.insert(name);
                    answer = "OK\n";
                } else if (line.compare(0, 5, "FIND ") == 0) {
                    const std::string name = line.substr(5, line.find('\n') - 5);
                    if (names_.count(name) != 0) answer = "OK\n";
                }
            }
            ::send(client, answer.data(), answer.size(), 0);
            ::close(client);
        }
    }

    int fd_ = -1;
    std::string path_;
    std::unordered_set<std::string> names_;
    std::thread thread_;
    std::atomic<bool> stop_{true};
};

}  // namespace keel::net
