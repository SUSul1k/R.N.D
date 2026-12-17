#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>
#include <random>

#include "file_io.hpp"
#include "session.hpp"

namespace rnd {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr unsigned block_size = 1024;
using namespace udp_packet;
constexpr auto retry_delay = 400ms;
constexpr int attempts     = 10;

// Формат датаграммы: тип (1 байт), номер передачи (4), номер части (4), данные.
void put_number(char* bytes, std::uint32_t value) {
    const auto number = htonl(value);
    std::memcpy(bytes, &number, 4);
}

std::uint32_t number_at(const char* bytes) {
    std::uint32_t number;
    std::memcpy(&number, bytes, 4);
    return ntohl(number);
}

void check_socket(int result) {
    if (result == SOCKET_ERROR) {
        throw std::runtime_error("UDP: Winsock " + std::to_string(WSAGetLastError()));
    }
}

struct DatagramSocket {
    SOCKET handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in peer{};

    ~DatagramSocket() { closesocket(handle); }

    void send_packet(Type type, unsigned id = 0, unsigned part = 0, const char* data = nullptr,
                     int length = 0) {
        char packet[header_size + block_size];
        packet[0] = static_cast<char>(type);
        put_number(packet + 1, id);
        put_number(packet + 5, part);
        if (length)
            std::memcpy(packet + header_size, data, length);
        const int sent = sendto(handle, packet, header_size + length, 0,
                                reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
        if (sent == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
            check_socket(sent);
        }
    }
};

struct Outgoing {
    unsigned id;
    std::string name;
    std::ifstream input;
    unsigned size;
    Clock::time_point deadline{};
    int retries = 0;

    Outgoing(const fs::path& path, unsigned transfer)
        : id(transfer), name(path.filename().u8string()) {
        validate_name(name);
        if (!fs::is_regular_file(path))
            throw std::runtime_error("File not found");
        input.open(path, std::ios::binary | std::ios::ate);
        const std::streamoff length = input.tellg();
        if (length < 0 || length > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error("Cannot read file or size exceeds 4 GiB - 1");
        }
        size = static_cast<unsigned>(length);
    }

    void answer(DatagramSocket& socket, Type type, unsigned index) {
        if (type == AskSize) {
            char bytes[4];
            put_number(bytes, size);
            socket.send_packet(Size, id, 0, bytes, 4);
        } else if (type == AskName) {
            socket.send_packet(Name, id, 0, name.data(), static_cast<int>(name.size()));
        } else if (type == AskPart) {
            const std::uint64_t offset = std::uint64_t(index) * block_size;
            if (offset >= size)
                return;
            const auto count = std::min(block_size, size - static_cast<unsigned>(offset));
            char data[block_size];
            input.seekg(static_cast<std::streamoff>(offset));
            if (!input.read(data, count))
                throw std::runtime_error("File read error");
            socket.send_packet(Part, id, index, data, count);
        } else {
            return;
        }
        deadline = Clock::now() + 2s;
        retries  = 0;
    }
};

struct Incoming {
    unsigned id;
    unsigned size = 0, remaining = 0, index = 0;
    Type request = AskSize;
    Clock::time_point deadline{};
    int retries = 0;
    fs::path name;
    TemporaryFile temporary;
    std::ofstream output;

    Incoming(unsigned transfer, const fs::path& folder)
        : id(transfer), temporary(folder), output(temporary.path(), std::ios::binary) {
        if (!output)
            throw std::runtime_error("Cannot open receive file");
    }

    // Дубликат старой части пропускаем. На диск пишем только ожидаемую часть.
    bool accept(Type type, unsigned part, const char* data, int length) {
        if (request == AskSize && type == Size && length == 4) {
            remaining = size = number_at(data);
            request          = AskName;
        } else if (request == AskName && type == Name) {
            name    = validate_name(std::string_view(data, length));
            request = AskPart;
        } else if (request == AskPart && type == Part && part == index &&
                   length == static_cast<int>(std::min(block_size, remaining))) {
            if (!output.write(data, length))
                throw std::runtime_error("File write error");
            remaining -= length;
            ++index;
        } else {
            return false;
        }
        retries  = 0;
        deadline = {};
        return request == AskPart && remaining == 0;
    }
};

}  // namespace

void run_udp(Session& session) {
    DatagramSocket socket;
    u_long mode = 1;
    check_socket(ioctlsocket(socket.handle, FIONBIO, &mode));
    sockaddr_in local{};
    local.sin_family      = AF_INET;
    sockaddr_in& endpoint = session.server ? local : socket.peer;
    endpoint.sin_family   = AF_INET;
    endpoint.sin_port     = htons(session.port);
    if (InetPtonW(AF_INET, session.address.c_str(), &endpoint.sin_addr) != 1) {
        throw std::invalid_argument("Invalid IPv4 address");
    }
    check_socket(bind(socket.handle, reinterpret_cast<sockaddr*>(&local), sizeof(local)));
    session.log(session.server ? L"Ожидаем UDP-клиента" : L"Ищем UDP-сервер");
    std::optional<Outgoing> outgoing;
    std::optional<Incoming> incoming;
    unsigned next_id    = std::random_device{}();
    unsigned last_saved = 0;
    auto hello_time     = Clock::now();
    int hello_count     = 0;

    while (!session.stop) {
        const auto now = Clock::now();
        if (!session.ready && !session.server && now >= hello_time) {
            if (++hello_count > attempts) {
                session.log(L"Сервер не ответил. Проверьте адрес и порт.");
                return;
            }
            socket.send_packet(Hello);
            hello_time = now + retry_delay;
        }

        if (session.ready && !outgoing && session.sending) {
            auto path = session.take_file();
            try {
                if (++next_id == 0)
                    ++next_id;
                outgoing.emplace(path, next_id);
                session.log(L"Отправляем " + path.filename().wstring());
            } catch (const std::exception& error) {
                session.log(L"Ошибка файла: " + describe(error));
                session.sending = false;
            }
        }

        // Повтор предложения также восстанавливает потерянное подтверждение Done.
        if (outgoing && now >= outgoing->deadline) {
            if (++outgoing->retries > attempts) {
                session.log(L"Получатель не подтвердил передачу");
                outgoing.reset();
                session.sending = false;
            } else {
                socket.send_packet(Offer, outgoing->id);
                outgoing->deadline = now + retry_delay;
            }
        }
        if (incoming && now >= incoming->deadline) {
            if (++incoming->retries > attempts) {
                socket.send_packet(Cancel, incoming->id);
                session.log(L"Истекло время ожидания данных");
                incoming.reset();
            } else {
                if (incoming->retries > 1) {
                    session.log(L"Повтор запроса: " +
                                (incoming->request == AskPart
                                     ? L"часть " + std::to_wstring(incoming->index + 1)
                                     : std::wstring(L"заголовок")));
                }
                socket.send_packet(incoming->request, incoming->id, incoming->index);
                incoming->deadline = now + retry_delay;
            }
        }

        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(socket.handle, &read_set);
        timeval timeout{0, 30000};
        const int ready = select(0, &read_set, nullptr, nullptr, &timeout);
        check_socket(ready);
        if (!ready)
            continue;

        char packet[header_size + block_size];
        sockaddr_in from{};
        int address_length = sizeof(from);
        const int count    = recvfrom(socket.handle, packet, sizeof(packet), 0,
                                      reinterpret_cast<sockaddr*>(&from), &address_length);
        if (count == SOCKET_ERROR) {
            const int error = WSAGetLastError();
            if (error == WSAEWOULDBLOCK || error == WSAEMSGSIZE)
                continue;
            check_socket(count);
        }
        if (count < header_size)
            continue;
        const auto type     = static_cast<Type>(packet[0]);
        const unsigned id   = number_at(packet + 1);
        const unsigned part = number_at(packet + 5);
        if (session.server && !session.ready && type == Hello)
            socket.peer = from;
        if (from.sin_addr.s_addr != socket.peer.sin_addr.s_addr ||
            from.sin_port != socket.peer.sin_port)
            continue;

        if ((session.server && type == Hello) || (!session.server && type == Welcome)) {
            if (session.server)
                socket.send_packet(Welcome);
            if (!session.ready.exchange(true))
                session.log(L"Можно отправлять файлы");
            continue;
        }
        if (!session.ready || id == 0)
            continue;

        if (type == Offer) {
            if (id == last_saved) {
                socket.send_packet(Done, id);
            } else if (!incoming) {
                incoming.emplace(id, session.folder);
            }
        } else if (outgoing && id == outgoing->id && (type == Done || type == Cancel)) {
            session.log(type == Done ? L"Получатель сохранил файл" : L"Получатель отменил приём");
            outgoing.reset();
            session.sending = false;
        } else if (outgoing && id == outgoing->id &&
                   (type == AskSize || type == AskName || type == AskPart)) {
            outgoing->answer(socket, type, part);
        } else if (incoming && id == incoming->id &&
                   incoming->accept(type, part, packet + header_size, count - header_size)) {
            incoming->output.close();
            if (!incoming->output)
                throw std::runtime_error("File close error");
            const auto path = incoming->temporary.save_as(incoming->name);
            session.log(L"Получено: " + path.wstring() + L" (" + std::to_wstring(incoming->size) +
                        L" байт)");
            last_saved = id;
            incoming.reset();
            socket.send_packet(Done, id);
        }
    }
}

}  // namespace rnd
