// SPDX-FileCopyrightText: 2027 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <sls/sls_detector_defs.h>

#include "SLSDetectorRequest.h"

namespace {
    // Sockets of SLSRequest, which SLSShutdownOtherConnections leaves alone. A socket is in the set from before it
    // exists for the kernel until after it is closed, so under the mutex every socket is known to be ours or not.
    std::mutex own_sockets_mutex;
    std::set<int> own_sockets;

    std::string Name(const sockaddr_in &server) {
        char address[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &server.sin_addr, address, sizeof(address));
        return std::string(address) + ":" + std::to_string(ntohs(server.sin_port));
    }

    class Connection {
        int fd;
        const sockaddr_in &server;
        const SLSDeadline deadline;

        [[noreturn]] void Fail(const std::string &what) const {
            throw std::runtime_error("Detector server " + Name(server) + " " + what);
        }

        // Waits until the socket can be read (POLLIN) or written (POLLOUT)
        void Wait(short events) const {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            pollfd p{.fd = fd, .events = events, .revents = 0};
            int ready = -1;
            if (left.count() > 0) {
                do {
                    ready = poll(&p, 1, static_cast<int>(left.count()));
                } while (ready < 0 && errno == EINTR);
            }
            if (ready <= 0)
                Fail("does not answer");
        }
    public:
        Connection(const sockaddr_in &in_server, SLSDeadline in_deadline) : server(in_server), deadline(in_deadline) {
            std::unique_lock ul(own_sockets_mutex);
            fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (fd < 0)
                Fail(std::string("cannot be reached: ") + strerror(errno));
            own_sockets.insert(fd);
        }

        // Not in the constructor: if that throws, the destructor does not close the socket, which would then
        // still connect later, and a detector server waits for ever for the request of a client that says nothing
        void Connect() const {
            if (connect(fd, reinterpret_cast<const sockaddr *>(&server), sizeof(server)) != 0) {
                int error = errno;
                if (error == EINPROGRESS) {
                    Wait(POLLOUT);
                    socklen_t len = sizeof(error);
                    getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len);
                }
                if (error != 0)
                    Fail(std::string("cannot be reached: ") + strerror(error));
            }
        }

        ~Connection() {
            std::unique_lock ul(own_sockets_mutex);
            own_sockets.erase(fd);
            close(fd);
        }

        Connection(const Connection &) = delete;
        Connection &operator=(const Connection &) = delete;

        void Send(const void *data, size_t size) const {
            auto ptr = static_cast<const char *>(data);
            while (size > 0) {
                const ssize_t n = send(fd, ptr, size, MSG_NOSIGNAL);
                if (n > 0) {
                    ptr += n;
                    size -= n;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    Wait(POLLOUT);
                } else if (errno != EINTR) {
                    Fail(std::string("closed the connection: ") + strerror(errno));
                }
            }
        }

        void Receive(void *data, size_t size) const {
            auto ptr = static_cast<char *>(data);
            while (size > 0) {
                const ssize_t n = recv(fd, ptr, size, 0);
                if (n > 0) {
                    ptr += n;
                    size -= n;
                } else if (n == 0) {
                    Fail("closed the connection");
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    Wait(POLLIN);
                } else if (errno != EINTR) {
                    Fail(std::string("closed the connection: ") + strerror(errno));
                }
            }
        }

        [[noreturn]] void FailWithMessage(const std::string &message) const { Fail("returned: " + message); }
    };
}

void SLSRequest(const sockaddr_in &server, int function, const void *args, size_t args_size,
                void *retval, size_t retval_size, SLSDeadline deadline) {
    Connection connection(server, deadline);
    connection.Connect();
    connection.Send(&function, sizeof(function));
    connection.Send(args, args_size);

    int ret = slsDetectorDefs::FAIL;
    connection.Receive(&ret, sizeof(ret));
    if (ret == slsDetectorDefs::FAIL) {
        char message[MAX_STR_LENGTH + 1] = {};
        connection.Receive(message, MAX_STR_LENGTH);
        connection.FailWithMessage(message);
    }
    connection.Receive(retval, retval_size);
}

void SLSShutdownOtherConnections(const std::vector<sockaddr_in> &servers) {
    // A socket that is still connecting has no peer to ask for (getpeername), so the kernel's table of TCP sockets
    // is read instead: "sl local_address rem_address st ... inode", with the address as the hexadecimal value of
    // the 32 bits as they are in memory, and the inode that fstat() gives for the socket.
    std::set<ino_t> inodes;
    std::ifstream table("/proc/self/net/tcp");
    std::string line;
    std::getline(table, line); // header
    while (std::getline(table, line)) {
        std::istringstream fields(line);
        std::string sl, local, remote, field;
        fields >> sl >> local >> remote;
        for (int i = 0; i < 6; i++)
            fields >> field; // st, queues, timer, retransmits, uid, timeout
        ino_t inode = 0;
        if (!(fields >> inode) || remote.size() != 13)
            continue;
        const auto address = static_cast<in_addr_t>(std::stoul(remote.substr(0, 8), nullptr, 16));
        const auto port = static_cast<in_port_t>(std::stoul(remote.substr(9), nullptr, 16));
        for (const auto &s : servers) {
            if (s.sin_addr.s_addr == address && ntohs(s.sin_port) == port)
                inodes.insert(inode);
        }
    }

    std::unique_lock ul(own_sockets_mutex);
    // Without a file descriptor left for the directory nothing is shut down; the caller tries again
    std::error_code no_descriptors;
    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/fd", no_descriptors)) {
        const int fd = std::stoi(entry.path().filename().string());
        if (own_sockets.contains(fd))
            continue;
        // Looked at and shut down through a duplicate: another thread may close `fd` at any moment, and the number
        // is then given to the next socket or file the process opens - of the HTTP server, of ZeroMQ. The duplicate
        // stays the socket it was found to be.
        const int duplicate = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (duplicate < 0)
            continue;
        struct stat st{};
        if (fstat(duplicate, &st) == 0 && S_ISSOCK(st.st_mode) && inodes.contains(st.st_ino))
            shutdown(duplicate, SHUT_RDWR);
        close(duplicate);
    }
}
