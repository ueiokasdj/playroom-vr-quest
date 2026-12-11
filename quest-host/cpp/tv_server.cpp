// SPDX-License-Identifier: GPL-2.0-or-later
#include "tv_server.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "log.h"

namespace {

// --- SHA-1 and base64, for the WebSocket handshake ----------------------------------------------

std::array<uint8_t, 20> Sha1(const std::string& text) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::vector<uint8_t> message(text.begin(), text.end());
    const uint64_t bits = uint64_t{message.size()} * 8;
    message.push_back(0x80);
    while (message.size() % 64 != 56) {
        message.push_back(0);
    }
    for (int i = 7; i >= 0; --i) {
        message.push_back(static_cast<uint8_t>(bits >> (i * 8)));
    }
    const auto rotl = [](uint32_t value, int count) {
        return (value << count) | (value >> (32 - count));
    };
    for (size_t chunk = 0; chunk < message.size(); chunk += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = uint32_t{message[chunk + i * 4]} << 24 |
                   uint32_t{message[chunk + i * 4 + 1]} << 16 |
                   uint32_t{message[chunk + i * 4 + 2]} << 8 | uint32_t{message[chunk + i * 4 + 3]};
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            const uint32_t temp = rotl(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl(b, 30);
            b = a;
            a = temp;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    std::array<uint8_t, 20> digest{};
    for (int i = 0; i < 5; ++i) {
        for (int j = 0; j < 4; ++j) {
            digest[i * 4 + j] = static_cast<uint8_t>(h[i] >> (24 - j * 8));
        }
    }
    return digest;
}

std::string Base64(const uint8_t* data, size_t size) {
    static constexpr char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < size; i += 3) {
        const uint32_t value = uint32_t{data[i]} << 16 |
                               (i + 1 < size ? uint32_t{data[i + 1]} << 8 : 0) |
                               (i + 2 < size ? uint32_t{data[i + 2]} : 0);
        out.push_back(table[(value >> 18) & 63]);
        out.push_back(table[(value >> 12) & 63]);
        out.push_back(i + 1 < size ? table[(value >> 6) & 63] : '=');
        out.push_back(i + 2 < size ? table[value & 63] : '=');
    }
    return out;
}

std::string JsonString(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char escaped[8];
            std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
            out += escaped;
        } else {
            out.push_back(c);
        }
    }
    return out + "\"";
}

std::vector<uint8_t> WsFrame(uint8_t opcode, const uint8_t* data, size_t size) {
    std::vector<uint8_t> frame;
    frame.reserve(size + 10);
    frame.push_back(static_cast<uint8_t>(0x80 | opcode));
    if (size < 126) {
        frame.push_back(static_cast<uint8_t>(size));
    } else if (size < 65536) {
        frame.push_back(126);
        frame.push_back(static_cast<uint8_t>(size >> 8));
        frame.push_back(static_cast<uint8_t>(size));
    } else {
        frame.push_back(127);
        for (int i = 7; i >= 0; --i) {
            frame.push_back(static_cast<uint8_t>(uint64_t{size} >> (i * 8)));
        }
    }
    frame.insert(frame.end(), data, data + size);
    return frame;
}

bool SendAll(int fd, const uint8_t* data, size_t size) {
    while (size > 0) {
        const ssize_t sent = ::send(fd, data, size, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        data += sent;
        size -= static_cast<size_t>(sent);
    }
    return true;
}

bool StartsWithKeyFrame(const std::vector<uint8_t>& unit, bool& has_parameter_sets) {
    // Looks through the NAL units for an IDR slice and for SPS/PPS.
    bool idr = false;
    has_parameter_sets = false;
    for (size_t i = 0; i + 3 < unit.size(); ++i) {
        if (unit[i] == 0 && unit[i + 1] == 0 && unit[i + 2] == 1) {
            const uint8_t type = unit[i + 3] & 0x1f;
            idr |= type == 5;
            has_parameter_sets |= type == 7;
            i += 2;
        }
    }
    return idr;
}

} // namespace

struct TvServer::Client {
    int fd{-1};
    uint32_t id{};
    std::string address;
    bool websocket{};
    std::atomic<bool> alive{true};
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::vector<uint8_t>> queue;
    size_t queued_video{};
    /// When each video message still in the queue was put there, oldest first.
    std::deque<std::chrono::steady_clock::time_point> video_times;
    bool waiting_key{true};
    std::thread sender;
    std::map<uint8_t, std::string> pad_names;
    /// What the keys of its gamepads start with: "c<n>:" until it says who it is for good.
    std::string prefix;
    std::string device;
};

TvServer::TvServer() = default;

TvServer::~TvServer() {
    Stop();
}

void TvServer::SetWebPage(std::string html) {
    std::scoped_lock lock{page_mutex};
    page = std::move(html);
}

bool TvServer::Start(const std::string& name_, uint16_t port_) {
    if (running) {
        return true;
    }
    name = name_;
    port = port_;
    listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) {
        LOGE("tv: socket: %s", std::strerror(errno));
        return false;
    }
    const int one = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listen_fd, 8) != 0) {
        LOGE("tv: cannot listen on port %u: %s", port, std::strerror(errno));
        ::close(listen_fd);
        listen_fd = -1;
        return false;
    }
    running = true;
    accept_thread = std::thread{[this] { AcceptLoop(); }};
    beacon_thread = std::thread{[this] { BeaconLoop(); }};
    encode_thread = std::thread{[this] { EncodeLoop(); }};
    audio_thread = std::thread{[this] { AudioLoop(); }};
    LOGI("tv: serving on port %u", port);
    return true;
}

void TvServer::Stop() {
    if (!running.exchange(false)) {
        return;
    }
    if (listen_fd >= 0) {
        ::shutdown(listen_fd, SHUT_RDWR);
        ::close(listen_fd);
        listen_fd = -1;
    }
    {
        std::scoped_lock lock{clients_mutex};
        for (auto& client : clients) {
            client->alive = false;
            ::shutdown(client->fd, SHUT_RDWR);
            client->cv.notify_all();
        }
    }
    for (auto* thread : {&accept_thread, &beacon_thread, &encode_thread, &audio_thread}) {
        if (thread->joinable()) {
            thread->join();
        }
    }
    // Client threads are detached; they end once their sockets are shut down.
}

// --- players --------------------------------------------------------------------------------

void TvServer::SetViewersChanged(std::function<void(size_t)> callback) {
    std::scoped_lock lock{viewers_mutex};
    viewers_changed = std::move(callback);
}

void TvServer::NoteViewers() {
    std::scoped_lock lock{viewers_mutex};
    if (viewers_changed) {
        viewers_changed(viewers.load());
    }
}

void TvServer::SetPadSink(PadSink sink_) {
    std::scoped_lock lock{players_mutex};
    sink = std::move(sink_);
    sent_present.fill(false);
    RouteLocked();
}

void TvServer::SetLocalController(const std::string& key, const std::string& controller_name,
                                  const PadState& pad, const std::string& device) {
    bool roster_changed = false;
    {
        std::scoped_lock lock{players_mutex};
        auto [it, added] = controllers.try_emplace(key);
        auto& controller = it->second;
        if (added) {
            controller.key = key;
            controller.remote = false;
            controller.device = device;
            controller.player = PlaceLocked(key, key == "headset", -1);
            roster_changed = true;
        }
        if (controller.name != controller_name) {
            controller.name = controller_name;
            roster_changed = true;
        }
        controller.pad = pad;
        controller.seen = std::chrono::steady_clock::now();
        RouteLocked();
    }
    if (roster_changed) {
        SendPlayers();
    }
}

void TvServer::RemoveController(const std::string& key) {
    bool removed = false;
    {
        std::scoped_lock lock{players_mutex};
        removed = controllers.erase(key) > 0;
        if (removed) {
            RouteLocked();
        }
    }
    if (removed) {
        SendPlayers();
    }
}

void TvServer::Assign(const std::string& key, int player) {
    {
        std::scoped_lock lock{players_mutex};
        auto it = controllers.find(key);
        if (it == controllers.end() || player < -1 || player >= Players) {
            return;
        }
        const int old_player = it->second.player;
        if (player >= 0) {
            for (auto& [other_key, other] : controllers) {
                if (other_key != key && other.player == player) {
                    other.player = old_player;
                    locks[other_key] = old_player;
                }
            }
            // One that is away now and locked to that player gives the place up as well.
            for (auto& [other_key, locked] : locks) {
                if (other_key != key && locked == player && !controllers.count(other_key)) {
                    locked = -2; // (Placed anew when it comes back.)
                }
            }
        }
        it->second.player = player;
        locks[key] = player;
        SaveStateLocked();
        LOGI("tv: %s plays as %d", key.c_str(), player + 1);
        RouteLocked();
    }
    SendPlayers();
}

int TvServer::PlaceLocked(const std::string& key, bool headset, int seat) {
    std::array<std::string, Players> holder{};
    for (const auto& [other_key, other] : controllers) {
        if (other_key != key && other.player >= 0 && other.player < Players) {
            holder[other.player] = other_key;
        }
    }
    if (headset) {
        // The headset player is player 1, whatever was there.
        if (!holder[0].empty()) {
            controllers[holder[0]].player = -1;
            locks[holder[0]] = -1;
        }
        return 0;
    }
    // A client's own gamepad plays in its place if nothing does yet; a controller paired to the
    // headset goes back to the place it was picked for, if that is still empty; anything else
    // waits, free, to be picked.
    int player = seat;
    if (player < 1) {
        const auto lock = locks.find(key);
        player = lock != locks.end() ? lock->second : -1;
    }
    if (player < 1 || player >= Players || !holder[player].empty()) {
        return -1;
    }
    locks[key] = player;
    SaveStateLocked();
    return player;
}

int TvServer::SeatOfLocked(const std::string& prefix) const {
    for (int seat = 1; seat < Players; ++seat) {
        if (seat_owner[seat] == prefix) {
            return seat;
        }
    }
    return -1;
}

int TvServer::ClaimSeatLocked(const std::string& prefix, const std::string& device,
                              int preferred) {
    int seat = SeatOfLocked(prefix);
    if (seat < 0) {
        const auto kept = seat_locks.find(prefix);
        for (int candidate : {kept != seat_locks.end() ? kept->second : -1, preferred, 1, 2, 3}) {
            if (candidate >= 1 && candidate < Players && seat_owner[candidate].empty()) {
                seat = candidate;
                break;
            }
        }
    }
    if (seat < 0) {
        return -1;
    }
    seat_owner[seat] = prefix;
    seat_name[seat] = device;
    seat_locks[prefix] = seat;
    SaveStateLocked();
    return seat;
}

void TvServer::ReleaseSeatLocked(const std::string& prefix) {
    for (int seat = 1; seat < Players; ++seat) {
        if (seat_owner[seat] == prefix) {
            seat_owner[seat].clear();
            seat_name[seat].clear();
        }
    }
}

void TvServer::SendYou(Client& client) {
    int seat;
    {
        std::scoped_lock lock{players_mutex};
        seat = SeatOfLocked(client.prefix);
    }
    const std::string you = "{\"type\":\"you\",\"prefix\":" + JsonString(client.prefix) +
                            ",\"address\":" + JsonString(client.address) +
                            ",\"seat\":" + std::to_string(seat) + "}";
    auto frame = WsFrame(0x1, reinterpret_cast<const uint8_t*>(you.data()), you.size());
    std::scoped_lock client_lock{client.mutex};
    client.queue.push_back(std::move(frame));
    client.cv.notify_one();
}

void TvServer::SaveStateLocked() {
    if (state_path.empty()) {
        return;
    }
    std::string text;
    for (const auto& [key, player] : locks) {
        if (player >= -1) {
            text += "lock " + std::to_string(player) + " " + key + "\n";
        }
    }
    for (const auto& [prefix, seat] : seat_locks) {
        text += "seat " + std::to_string(seat) + " " + prefix + "\n";
    }
    const std::string temporary = state_path + ".new";
    if (FILE* file = std::fopen(temporary.c_str(), "w")) {
        std::fwrite(text.data(), 1, text.size(), file);
        std::fclose(file);
        std::rename(temporary.c_str(), state_path.c_str());
    }
}

void TvServer::SetStateFile(const std::string& path) {
    std::scoped_lock lock{players_mutex};
    state_path = path;
    FILE* file = std::fopen(path.c_str(), "r");
    if (!file) {
        return;
    }
    char line[512];
    while (std::fgets(line, sizeof(line), file)) {
        std::string text{line};
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
            text.pop_back();
        }
        int value = 0;
        char key[480];
        if (std::sscanf(text.c_str(), "lock %d %479s", &value, key) == 2 && value >= -1 &&
                   value < Players) {
            locks[key] = value;
        } else if (std::sscanf(text.c_str(), "seat %d %479s", &value, key) == 2 && value >= 1 &&
                   value < Players) {
            seat_locks[key] = value;
        }
    }
    std::fclose(file);
    LOGI("tv: %zu controllers remembered", locks.size());
}

void TvServer::ShowVrControls(int controls) {
    {
        std::scoped_lock lock{players_mutex};
        if (vr_controls == controls) {
            return;
        }
        vr_controls = controls;
    }
    SendPlayers();
}

void TvServer::RouteLocked() {
    if (!sink) {
        return;
    }
    std::array<PadState, Players> pads{};
    std::array<bool, Players> present{};
    for (const auto& [key, controller] : controllers) {
        if (controller.player >= 0 && controller.player < Players) {
            pads[controller.player] = controller.pad;
            present[controller.player] = true;
        }
    }
    for (int player = 0; player < Players; ++player) {
        if (!(pads[player] == sent_pads[player]) || present[player] != sent_present[player]) {
            sent_pads[player] = pads[player];
            sent_present[player] = present[player];
            sink(player, pads[player], present[player]);
        }
    }
}

void TvServer::ExpireRemote() {
    bool changed = false;
    {
        std::scoped_lock lock{players_mutex};
        const auto now = std::chrono::steady_clock::now();
        for (auto it = controllers.begin(); it != controllers.end();) {
            if (it->second.remote && now - it->second.seen > std::chrono::seconds{3}) {
                it = controllers.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
        if (changed) {
            RouteLocked();
        }
    }
    if (changed) {
        SendPlayers();
    }
}

std::string TvServer::PlayersJson() {
    std::string json = "{\"type\":\"players\",\"name\":" + JsonString(name) +
                       ",\"viewers\":" + std::to_string(viewers.load());
    std::scoped_lock lock{players_mutex};
    json += ",\"vr_controls\":" + std::to_string(vr_controls) + ",\"controllers\":[";
    bool first = true;
    for (const auto& [key, controller] : controllers) {
        json += first ? "" : ",";
        first = false;
        json += "{\"key\":" + JsonString(key) + ",\"name\":" + JsonString(controller.name) +
                ",\"device\":" + JsonString(controller.device) +
                ",\"player\":" + std::to_string(controller.player) +
                ",\"remote\":" + (controller.remote ? "true" : "false") +
                ",\"local\":" + (key.rfind("quest:", 0) == 0 ? "true" : "false") + "}";
    }
    json += "],\"seats\":[";
    for (int seat = 0; seat < Players; ++seat) {
        json += (seat ? "," : "") + JsonString(seat_name[seat]);
    }
    return json + "]}";
}

void TvServer::SendPlayers() {
    const std::string json = PlayersJson();
    Broadcast(WsFrame(0x1, reinterpret_cast<const uint8_t*>(json.data()), json.size()), false);
}

// --- pictures ------------------------------------------------------------------------------

void TvServer::SubmitPicture(const uint8_t* nv12, uint32_t width, uint32_t height) {
    if (viewers.load() == 0 || width == 0 || height == 0) {
        return;
    }
    std::scoped_lock lock{picture_mutex};
    const size_t size = size_t{width} * height * 3 / 2;
    picture.assign(nv12, nv12 + size);
    picture_width = width;
    picture_height = height;
    picture_new = true;
}

void TvServer::EncodeLoop() {
    std::unique_ptr<TvEncoder> encoder;
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> local;
    std::vector<TvEncoder::Unit> units;
    const auto start = std::chrono::steady_clock::now();
    auto last_expire = start;
    auto last_key_request = start - std::chrono::seconds{1};
    auto last_congestion = start;
    uint32_t bitrate_full = 0, bitrate_now = 0;
    while (running) {
        bool have = false;
        uint32_t new_width = 0, new_height = 0;
        {
            std::scoped_lock lock{picture_mutex};
            if (picture_new) {
                local.swap(picture);
                new_width = picture_width;
                new_height = picture_height;
                picture_new = false;
                have = true;
            }
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - last_expire > std::chrono::seconds{1}) {
            last_expire = now;
            ExpireRemote();
        }
        if (viewers.load() == 0 && encoder) {
            encoder->Stop();
            encoder.reset();
            width = height = 0;
            // The next viewer learns the size when the stream starts again.
            std::scoped_lock lock{config_mutex};
            stream_width = stream_height = 0;
            config.clear();
        }
        if (have) {
            if (!encoder || new_width != width || new_height != height) {
                if (encoder) {
                    encoder->Stop();
                }
                encoder = TvEncoder::Create();
                width = new_width;
                height = new_height;
                // About 0.15 bits a pixel at 30 a second: 4 Mbit/s for 1280x720.
                const uint32_t bitrate = std::max<uint32_t>(1'000'000, width * height * 30 / 7);
                bitrate_full = bitrate;
                bitrate_now = bitrate;
                if (!encoder || !encoder->Start(width, height, 30, bitrate)) {
                    LOGE("tv: no H.264 encoder for %ux%u", width, height);
                    encoder.reset();
                    width = height = 0;
                    continue;
                }
                {
                    std::scoped_lock lock{config_mutex};
                    config.clear();
                    stream_width = width;
                    stream_height = height;
                }
                const uint8_t hello[7] = {0x01,
                                          static_cast<uint8_t>(width >> 8),
                                          static_cast<uint8_t>(width),
                                          static_cast<uint8_t>(height >> 8),
                                          static_cast<uint8_t>(height),
                                          0,
                                          30};
                Broadcast(WsFrame(0x2, hello, sizeof(hello)), false);
                {
                    std::scoped_lock lock{clients_mutex};
                    for (auto& client : clients) {
                        std::scoped_lock client_lock{client->mutex};
                        client->waiting_key = true;
                    }
                }
                LOGI("tv: encoding %ux%u at %u bit/s", width, height, bitrate);
            }
            // (A key frame at most twice a second: they are what fills the Wi-Fi.)
            if (now - last_key_request > std::chrono::milliseconds{500} &&
                key_wanted.exchange(false)) {
                last_key_request = now;
                encoder->RequestKeyFrame();
            }
            // The bit rate follows what the slowest viewer's Wi-Fi takes: down by a third when
            // pictures had to be dropped, back up a tenth every five quiet seconds.
            if (congested.exchange(false)) {
                const uint32_t lower = std::max<uint32_t>(800'000, bitrate_now * 2 / 3);
                if (lower != bitrate_now) {
                    bitrate_now = lower;
                    encoder->SetBitrate(bitrate_now);
                    LOGI("tv: the stream goes down to %u bit/s", bitrate_now);
                }
                last_congestion = now;
            } else if (bitrate_now < bitrate_full &&
                       now - last_congestion > std::chrono::seconds{5}) {
                bitrate_now = std::min(bitrate_full, bitrate_now + bitrate_full / 10);
                last_congestion = now;
                encoder->SetBitrate(bitrate_now);
            }
            const int64_t time_us =
                std::chrono::duration_cast<std::chrono::microseconds>(now - start).count();
            encoder->Encode(local.data(), time_us);
        }
        if (encoder) {
            units.clear();
            encoder->Drain(units);
            for (auto& unit : units) {
                if (unit.config) {
                    std::scoped_lock lock{config_mutex};
                    config = unit.data;
                    continue;
                }
                bool has_parameter_sets = false;
                const bool key = unit.key || StartsWithKeyFrame(unit.data, has_parameter_sets);
                std::vector<uint8_t> message;
                message.reserve(unit.data.size() + 16 + config.size());
                message.push_back(0x02);
                message.push_back(key ? 1 : 0);
                for (int i = 7; i >= 0; --i) {
                    message.push_back(static_cast<uint8_t>(uint64_t(unit.time_us) >> (i * 8)));
                }
                if (key && !has_parameter_sets) {
                    std::scoped_lock lock{config_mutex};
                    message.insert(message.end(), config.begin(), config.end());
                }
                message.insert(message.end(), unit.data.begin(), unit.data.end());
                Broadcast(WsFrame(0x2, message.data(), message.size()), true);
            }
        }
        if (!have) {
            std::this_thread::sleep_for(std::chrono::milliseconds{3});
        }
    }
    if (encoder) {
        encoder->Stop();
    }
}

// --- sound ---------------------------------------------------------------------------------

namespace {
/// Sound kept for a port at most, and what a port has before it is mixed in (again): a little
/// room for the game's uneven pace, never a growing delay.
constexpr size_t AudioMostFrames = TvServer::AudioRate / 4;
constexpr size_t AudioStartFrames = TvServer::AudioRate * 3 / 50;
constexpr size_t AudioChunkFrames = TvServer::AudioRate / 50; // 20 ms
} // namespace

void TvServer::SubmitAudio(int port, const int16_t* samples, size_t frames, uint32_t rate) {
    if (viewers.load() == 0 || rate < 8000 || frames == 0) {
        return;
    }
    std::scoped_lock lock{audio_mutex};
    AudioPort& out = audio_ports[port];
    // Linear resampling to AudioRate, carried over from one call to the next: positions count
    // along the last frame of the call before (0) and this call's frames (1 to `frames`).
    const double step = double(rate) / AudioRate;
    const auto at = [&](size_t index, int channel) -> double {
        return index == 0 ? out.last[channel] : samples[(index - 1) * 2 + channel];
    };
    double position = out.phase;
    while (position < double(frames)) {
        const size_t index = static_cast<size_t>(position);
        const double t = position - double(index);
        for (int c = 0; c < 2; ++c) {
            const double a = at(index, c);
            const double b = at(index + 1, c);
            out.samples.push_back(static_cast<int16_t>(std::lround(a + (b - a) * t)));
        }
        position += step;
    }
    out.phase = position - double(frames);
    out.last[0] = samples[(frames - 1) * 2];
    out.last[1] = samples[(frames - 1) * 2 + 1];
    while (out.samples.size() > AudioMostFrames * 2) {
        out.samples.pop_front();
    }
}

void TvServer::EndAudio(int port) {
    std::scoped_lock lock{audio_mutex};
    audio_ports.erase(port);
}

void TvServer::AudioLoop() {
    std::map<int, bool> playing;
    std::vector<int32_t> mix(AudioChunkFrames * 2);
    std::vector<uint8_t> message;
    const auto start = std::chrono::steady_clock::now();
    auto next = start;
    while (running) {
        next += std::chrono::milliseconds{20};
        const auto now = std::chrono::steady_clock::now();
        if (next < now - std::chrono::milliseconds{100}) {
            next = now; // (Asleep for a while: no catching up.)
        }
        std::this_thread::sleep_until(next);
        if (viewers.load() == 0) {
            std::scoped_lock lock{audio_mutex};
            audio_ports.clear();
            playing.clear();
            continue;
        }
        std::fill(mix.begin(), mix.end(), 0);
        bool any = false;
        {
            std::scoped_lock lock{audio_mutex};
            for (auto& [port, in] : audio_ports) {
                bool& on = playing[port];
                if (!on && in.samples.size() >= AudioStartFrames * 2) {
                    on = true;
                }
                if (!on) {
                    continue;
                }
                const size_t take = std::min(in.samples.size(), mix.size());
                for (size_t i = 0; i < take; ++i) {
                    mix[i] += in.samples.front();
                    in.samples.pop_front();
                }
                any = any || take > 0;
                if (take < mix.size()) {
                    on = false; // Ran dry: it waits for a little again.
                }
            }
        }
        if (!any) {
            continue;
        }
        const uint64_t time_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(next - start).count());
        message.clear();
        message.push_back(0x03);
        for (int i = 7; i >= 0; --i) {
            message.push_back(static_cast<uint8_t>(time_us >> (i * 8)));
        }
        for (const int32_t sample : mix) {
            const int16_t value = static_cast<int16_t>(std::clamp(sample, -32768, 32767));
            message.push_back(static_cast<uint8_t>(value));
            message.push_back(static_cast<uint8_t>(uint16_t(value) >> 8));
        }
        Broadcast(WsFrame(0x2, message.data(), message.size()), false);
    }
}

void TvServer::Broadcast(const std::vector<uint8_t>& frame, bool video) {
    // A video frame tells whether it is a key frame in its third byte (after the WebSocket
    // header of 2 or 4 bytes and the message type).
    bool key = false;
    if (video) {
        const size_t header = frame[1] == 126 ? 4 : frame[1] == 127 ? 10 : 2;
        key = frame.size() > header + 1 && (frame[header + 1] & 1) != 0;
    }
    std::scoped_lock lock{clients_mutex};
    for (auto& client : clients) {
        if (!client->websocket || !client->alive) {
            continue;
        }
        std::scoped_lock client_lock{client->mutex};
        if (video) {
            // Never let a slow client fall behind: what it cannot take in time is dropped up to
            // the next key frame, and one is asked for.
            // What has waited half a second to be sent is late: the client skips to the next
            // key frame (a key frame is large: going by bytes alone dropped every one, and the
            // picture froze), and the stream gets lighter.
            const auto now = std::chrono::steady_clock::now();
            const bool late = !client->video_times.empty() &&
                              now - client->video_times.front() > std::chrono::milliseconds{500};
            if (!client->waiting_key && (late || client->queued_video > 3'000'000)) {
                client->waiting_key = true;
                key_wanted = true;
                congested = true;
                LOGI("tv: %s falls behind: pictures dropped up to the next key frame",
                     client->address.c_str());
            }
            if (client->waiting_key) {
                if (!key) {
                    continue;
                }
                client->waiting_key = false;
            }
            client->queued_video += frame.size();
            client->video_times.push_back(now);
        }
        client->queue.push_back(frame);
        client->cv.notify_one();
    }
}

// --- connections ---------------------------------------------------------------------------

void TvServer::AcceptLoop() {
    while (running) {
        pollfd poll_fd{.fd = listen_fd, .events = POLLIN, .revents = 0};
        if (::poll(&poll_fd, 1, 250) <= 0) {
            continue;
        }
        sockaddr_in peer{};
        socklen_t length = sizeof(peer);
        const int fd = ::accept4(listen_fd, reinterpret_cast<sockaddr*>(&peer), &length,
                                 SOCK_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        const int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        // A small send buffer: what the Wi-Fi cannot take in time waits here, where it is
        // counted and dropped (Broadcast), not unseen in the system's buffer for seconds.
        const int send_buffer = 192 * 1024;
        ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer));
        auto client = std::make_shared<Client>();
        client->fd = fd;
        char text[INET_ADDRSTRLEN]{};
        ::inet_ntop(AF_INET, &peer.sin_addr, text, sizeof(text));
        client->address = text;
        {
            std::scoped_lock lock{clients_mutex};
            client->id = next_client_id++;
            clients.push_back(client);
        }
        std::thread{[this, client] { ServeClient(client); }}.detach();
    }
}

void TvServer::ServeClient(std::shared_ptr<Client> client) {
    const int fd = client->fd;
    std::string request;
    char buffer[4096];
    // The HTTP request, up to its blank line.
    while (request.find("\r\n\r\n") == std::string::npos && request.size() < 16384) {
        pollfd poll_fd{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&poll_fd, 1, 5000) <= 0) {
            break;
        }
        const ssize_t count = ::recv(fd, buffer, sizeof(buffer), 0);
        if (count <= 0) {
            break;
        }
        request.append(buffer, static_cast<size_t>(count));
    }
    const size_t header_end = request.find("\r\n\r\n");
    std::vector<uint8_t> pending;
    if (header_end != std::string::npos) {
        pending.assign(request.begin() + static_cast<long>(header_end + 4), request.end());
        request.resize(header_end + 4);
    }
    if (header_end == std::string::npos || !HandleHttp(*client, request)) {
        client->alive = false;
    }

    if (client->alive && client->websocket) {
        ++viewers;
        key_wanted = true;
        LOGI("tv: %s watches (%zu watching)", client->address.c_str(), viewers.load());
        NoteViewers();
        client->sender = std::thread{[client] {
            while (client->alive) {
                std::vector<uint8_t> frame;
                {
                    std::unique_lock lock{client->mutex};
                    client->cv.wait_for(lock, std::chrono::milliseconds{500}, [&] {
                        return !client->queue.empty() || !client->alive;
                    });
                    if (client->queue.empty()) {
                        continue;
                    }
                    frame = std::move(client->queue.front());
                    client->queue.pop_front();
                    if (!frame.empty() && (frame[0] & 0x0f) == 0x2) {
                        const size_t header = frame[1] == 126 ? 4 : frame[1] == 127 ? 10 : 2;
                        if (frame.size() > header && frame[header] == 0x02) {
                            client->queued_video -= std::min(client->queued_video, frame.size());
                            if (!client->video_times.empty()) {
                                client->video_times.pop_front();
                            }
                        }
                    }
                }
                if (!SendAll(client->fd, frame.data(), frame.size())) {
                    client->alive = false;
                }
            }
        }};
        // Where the stream already runs, the client learns its size at once.
        {
            std::scoped_lock lock{config_mutex};
            if (stream_width != 0) {
                const uint8_t hello[7] = {0x01,
                                          static_cast<uint8_t>(stream_width >> 8),
                                          static_cast<uint8_t>(stream_width),
                                          static_cast<uint8_t>(stream_height >> 8),
                                          static_cast<uint8_t>(stream_height),
                                          0,
                                          30};
                auto frame = WsFrame(0x2, hello, sizeof(hello));
                std::scoped_lock client_lock{client->mutex};
                client->queue.push_back(std::move(frame));
                client->cv.notify_one();
            }
        }
        {
            // Who the client is, so that it knows its own gamepads in the list of players.
            // (Its place comes once it says who it is for good, or with its first gamepad.)
            client->prefix = "c" + std::to_string(client->id) + ":";
            SendYou(*client);
            const std::string json = PlayersJson();
            std::scoped_lock client_lock{client->mutex};
            client->queue.push_back(
                WsFrame(0x1, reinterpret_cast<const uint8_t*>(json.data()), json.size()));
            client->cv.notify_one();
        }

        // WebSocket frames from the client.
        std::vector<uint8_t> data = std::move(pending);
        std::vector<uint8_t> message;
        uint8_t message_opcode = 0;
        while (client->alive && running) {
            // Parse whatever whole frames there are.
            while (data.size() >= 2) {
                const uint8_t opcode = data[0] & 0x0f;
                const bool fin = (data[0] & 0x80) != 0;
                const bool masked = (data[1] & 0x80) != 0;
                uint64_t length = data[1] & 0x7f;
                size_t offset = 2;
                if (length == 126) {
                    if (data.size() < 4) {
                        break;
                    }
                    length = uint64_t{data[2]} << 8 | data[3];
                    offset = 4;
                } else if (length == 127) {
                    if (data.size() < 10) {
                        break;
                    }
                    length = 0;
                    for (int i = 0; i < 8; ++i) {
                        length = length << 8 | data[2 + i];
                    }
                    offset = 10;
                }
                if (length > (1u << 20)) {
                    client->alive = false;
                    break;
                }
                uint8_t mask[4]{};
                if (masked) {
                    if (data.size() < offset + 4) {
                        break;
                    }
                    std::memcpy(mask, data.data() + offset, 4);
                    offset += 4;
                }
                if (data.size() < offset + length) {
                    break;
                }
                std::vector<uint8_t> payload(data.begin() + static_cast<long>(offset),
                                             data.begin() + static_cast<long>(offset + length));
                if (masked) {
                    for (size_t i = 0; i < payload.size(); ++i) {
                        payload[i] ^= mask[i % 4];
                    }
                }
                data.erase(data.begin(), data.begin() + static_cast<long>(offset + length));
                if (opcode == 0x8) {
                    client->alive = false;
                    break;
                }
                if (opcode == 0x9) {
                    auto pong = WsFrame(0xA, payload.data(), payload.size());
                    std::scoped_lock lock{client->mutex};
                    client->queue.push_back(std::move(pong));
                    client->cv.notify_one();
                    continue;
                }
                if (opcode == 0xA) {
                    continue;
                }
                if (opcode != 0x0) {
                    message_opcode = opcode;
                    message.clear();
                }
                message.insert(message.end(), payload.begin(), payload.end());
                if (fin) {
                    HandleMessage(*client, message.data(), message.size(), message_opcode == 0x1);
                    message.clear();
                }
            }
            if (!client->alive) {
                break;
            }
            pollfd poll_fd{.fd = fd, .events = POLLIN, .revents = 0};
            const int ready = ::poll(&poll_fd, 1, 500);
            if (ready < 0 && errno != EINTR) {
                break;
            }
            if (ready <= 0) {
                continue;
            }
            const ssize_t count = ::recv(fd, buffer, sizeof(buffer), 0);
            if (count <= 0) {
                break;
            }
            data.insert(data.end(), buffer, buffer + count);
        }
        client->alive = false;
        client->cv.notify_all();
        if (client->sender.joinable()) {
            client->sender.join();
        }
        --viewers;
        LOGI("tv: %s left (%zu watching)", client->address.c_str(), viewers.load());
        NoteViewers();
        // Its gamepads leave the game with it.
        const std::string prefix = client->prefix;
        std::vector<std::string> gone;
        {
            std::scoped_lock lock{players_mutex};
            for (const auto& [key, controller] : controllers) {
                if (key.rfind(prefix, 0) == 0) {
                    gone.push_back(key);
                }
            }
        }
        for (const auto& key : gone) {
            RemoveController(key);
        }
        {
            // Its place is free again (what plays there from the headset stays, for whoever
            // takes the place next, or for it when it comes back).
            std::scoped_lock lock{players_mutex};
            ReleaseSeatLocked(prefix);
        }
        SendPlayers();
    }

    ::shutdown(fd, SHUT_RDWR);
    ::close(fd);
    std::scoped_lock lock{clients_mutex};
    clients.erase(std::remove(clients.begin(), clients.end(), client), clients.end());
}

bool TvServer::HandleHttp(Client& client, const std::string& request) {
    const size_t line_end = request.find("\r\n");
    const std::string line = request.substr(0, line_end);
    std::string lower = request;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto header = [&](const std::string& field) -> std::string {
        const size_t at = lower.find("\r\n" + field + ":");
        if (at == std::string::npos) {
            return {};
        }
        size_t begin = at + field.size() + 3;
        const size_t end = request.find("\r\n", begin);
        while (begin < end && request[begin] == ' ') {
            ++begin;
        }
        return request.substr(begin, end - begin);
    };

    const auto reply = [&](const std::string& status, const std::string& type,
                           const std::string& body) {
        const std::string head = "HTTP/1.1 " + status + "\r\nContent-Type: " + type +
                                 "\r\nContent-Length: " + std::to_string(body.size()) +
                                 "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
        SendAll(client.fd, reinterpret_cast<const uint8_t*>(head.data()), head.size());
        SendAll(client.fd, reinterpret_cast<const uint8_t*>(body.data()), body.size());
    };

    if (line.rfind("GET /ws", 0) == 0 && !header("sec-websocket-key").empty()) {
        const std::string key = header("sec-websocket-key");
        const auto digest = Sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
        const std::string response =
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " +
            Base64(digest.data(), digest.size()) + "\r\n\r\n";
        if (!SendAll(client.fd, reinterpret_cast<const uint8_t*>(response.data()),
                     response.size())) {
            return false;
        }
        client.websocket = true;
        return true;
    }
    if (line.rfind("GET / ", 0) == 0 || line.rfind("GET /index.html", 0) == 0 ||
        line.rfind("GET /?", 0) == 0) {
        std::string body;
        {
            std::scoped_lock lock{page_mutex};
            body = page.empty() ? "<!DOCTYPE html><title>PlayRoom VR TV</title>No page." : page;
        }
        reply("200 OK", "text/html; charset=utf-8", body);
        return false;
    }
    if (line.rfind("GET /players", 0) == 0) {
        reply("200 OK", "application/json", PlayersJson());
        return false;
    }
    reply("404 Not Found", "text/plain", "not here\n");
    return false;
}

void TvServer::HandleMessage(Client& client, const uint8_t* data, size_t size, bool text) {
    if (text || size == 0) {
        return;
    }
    const std::string prefix = client.prefix;
    switch (data[0]) {
    case 0x10: {
        if (size < 2) {
            return;
        }
        const size_t count = data[1];
        size_t offset = 2;
        bool roster_changed = false;
        bool seated = false;
        {
            std::scoped_lock lock{players_mutex};
            if (count > 0 && SeatOfLocked(prefix) < 0) {
                seated = ClaimSeatLocked(prefix, client.address, -1) >= 0;
            }
            for (size_t i = 0; i < count && offset + 11 <= size; ++i, offset += 11) {
                const uint8_t id = data[offset];
                PadState pad;
                pad.buttons = uint32_t{data[offset + 1]} | uint32_t{data[offset + 2]} << 8 |
                              uint32_t{data[offset + 3]} << 16 | uint32_t{data[offset + 4]} << 24;
                pad.left_x = data[offset + 5];
                pad.left_y = data[offset + 6];
                pad.right_x = data[offset + 7];
                pad.right_y = data[offset + 8];
                pad.left_trigger = data[offset + 9];
                pad.right_trigger = data[offset + 10];
                const std::string key = prefix + std::to_string(id);
                auto [it, added] = controllers.try_emplace(key);
                auto& controller = it->second;
                if (added) {
                    controller.key = key;
                    controller.remote = true;
                    const auto name_it = client.pad_names.find(id);
                    controller.name = name_it != client.pad_names.end()
                                          ? name_it->second
                                          : "Gamepad " + std::to_string(id + 1);
                    controller.device =
                        client.device.empty() ? client.address : client.device;
                    controller.player = PlaceLocked(key, false, SeatOfLocked(prefix));
                    roster_changed = true;
                    LOGI("tv: %s joins as player %d", controller.name.c_str(),
                         controller.player + 1);
                }
                controller.pad = pad;
                controller.seen = std::chrono::steady_clock::now();
            }
            RouteLocked();
        }
        if (seated) {
            SendYou(client);
        }
        if (roster_changed || seated) {
            SendPlayers();
        }
        break;
    }
    case 0x11: {
        if (size < 3 || size < size_t{2} + data[1] + 1) {
            return;
        }
        const std::string key(reinterpret_cast<const char*>(data + 2), data[1]);
        const int player = static_cast<int8_t>(data[2 + data[1]]);
        // A client only changes its own place: it puts a free controller there (one paired
        // to the headset, or one of its own), or takes the one there out.
        bool allowed = false;
        {
            std::scoped_lock lock{players_mutex};
            const int seat = SeatOfLocked(prefix);
            const auto it = controllers.find(key);
            const bool own = !prefix.empty() && key.rfind(prefix, 0) == 0;
            const bool local = key.rfind("quest:", 0) == 0;
            if (it != controllers.end() && seat >= 1) {
                if (player < 0) {
                    allowed = it->second.player == seat;
                } else {
                    allowed = player == seat && it->second.player < 0 && (own || local);
                }
            }
            if (allowed) {
                if (player >= 0) {
                    for (auto& [other_key, other] : controllers) {
                        if (other.player == player) {
                            other.player = -1;
                            locks[other_key] = -1;
                        }
                    }
                }
                it->second.player = player;
                locks[key] = player;
                SaveStateLocked();
                RouteLocked();
                LOGI("tv: %s plays as %d", key.c_str(), player + 1);
            }
        }
        if (!allowed) {
            LOGI("tv: %s may not put %s in player %d's place", client.address.c_str(),
                 key.c_str(), player + 1);
        }
        SendPlayers();
        break;
    }
    case 0x12: {
        if (size < 3 || size < size_t{3} + data[2]) {
            return;
        }
        const uint8_t id = data[1];
        std::string pad_name(reinterpret_cast<const char*>(data + 3), data[2]);
        client.pad_names[id] = pad_name;
        bool renamed = false;
        {
            std::scoped_lock lock{players_mutex};
            auto it = controllers.find(prefix + std::to_string(id));
            if (it != controllers.end()) {
                it->second.name = pad_name;
                renamed = true;
            }
        }
        if (renamed) {
            SendPlayers();
        }
        break;
    }
    case 0x13:
        key_wanted = true;
        break;
    case 0x14: {
        // Who the client is for good: its gamepads keep the places they were locked to.
        if (size < 2 || size < size_t{3} + data[1]) {
            return;
        }
        std::string id(reinterpret_cast<const char*>(data + 2), data[1]);
        const size_t name_at = 2 + data[1];
        std::string device_name;
        if (size > name_at && size >= name_at + 1 + data[name_at]) {
            device_name.assign(reinterpret_cast<const char*>(data + name_at + 1), data[name_at]);
        }
        id.erase(std::remove_if(id.begin(), id.end(),
                                [](char c) { return !std::isalnum(static_cast<unsigned char>(c)) &&
                                                    c != '-'; }),
                 id.end());
        if (id.empty() || id.size() > 64) {
            return;
        }
        std::vector<std::string> old_keys;
        {
            std::scoped_lock lock{players_mutex};
            for (const auto& [key, controller] : controllers) {
                if (key.rfind(client.prefix, 0) == 0) {
                    old_keys.push_back(key);
                }
            }
        }
        for (const auto& key : old_keys) {
            RemoveController(key);
        }
        const std::string new_prefix = "d" + id + ":";
        client.device = device_name.empty() ? client.address : device_name;
        int seat;
        {
            std::scoped_lock lock{players_mutex};
            const int had = SeatOfLocked(client.prefix);
            ReleaseSeatLocked(client.prefix);
            // (The same device connected twice keeps one place.)
            seat = SeatOfLocked(new_prefix);
            client.prefix = new_prefix;
            if (seat < 0) {
                seat = ClaimSeatLocked(new_prefix, client.device, had);
            }
        }
        LOGI("tv: %s is %s, player %d", client.address.c_str(), client.device.c_str(), seat + 1);
        SendYou(client);
        SendPlayers();
        break;
    }
    case 0x16: {
        // Another free place.
        if (size < 2 || data[1] < 1 || data[1] >= Players) {
            return;
        }
        const int target = data[1];
        bool moved = false;
        {
            std::scoped_lock lock{players_mutex};
            const int seat = SeatOfLocked(prefix);
            if (seat >= 1 && seat != target && seat_owner[target].empty()) {
                bool target_has = false;
                for (const auto& [key, controller] : controllers) {
                    target_has = target_has || controller.player == target;
                }
                for (auto& [key, controller] : controllers) {
                    if (controller.player == seat && !target_has) {
                        controller.player = target;
                        locks[key] = target;
                    } else if (controller.player == seat) {
                        controller.player = -1;
                        locks[key] = -1;
                    }
                }
                seat_owner[target] = prefix;
                seat_name[target] = seat_name[seat];
                seat_owner[seat].clear();
                seat_name[seat].clear();
                seat_locks[prefix] = target;
                SaveStateLocked();
                RouteLocked();
                moved = true;
            }
        }
        if (moved) {
            SendYou(client);
        }
        SendPlayers();
        break;
    }
    default:
        break;
    }
}

void TvServer::BeaconLoop() {
    beacon_fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (beacon_fd < 0) {
        return;
    }
    const int one = 1;
    ::setsockopt(beacon_fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    ::setsockopt(beacon_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(BeaconPort);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    // Companions may also ask ("PLAYROOMVR/1 ?"): the answer goes straight back to them.
    const bool can_answer =
        ::bind(beacon_fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0;
    const std::string beacon = "PLAYROOMVR/1 " + std::to_string(port) + " " + name;
    sockaddr_in everyone{};
    everyone.sin_family = AF_INET;
    everyone.sin_port = htons(BeaconPort);
    everyone.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    auto next_beacon = std::chrono::steady_clock::now();
    while (running) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_beacon) {
            ::sendto(beacon_fd, beacon.data(), beacon.size(), 0,
                     reinterpret_cast<sockaddr*>(&everyone), sizeof(everyone));
            next_beacon = now + std::chrono::seconds{1};
        }
        if (!can_answer) {
            std::this_thread::sleep_for(std::chrono::milliseconds{250});
            continue;
        }
        pollfd poll_fd{.fd = beacon_fd, .events = POLLIN, .revents = 0};
        if (::poll(&poll_fd, 1, 250) <= 0) {
            continue;
        }
        char query[128];
        sockaddr_in from{};
        socklen_t length = sizeof(from);
        const ssize_t count = ::recvfrom(beacon_fd, query, sizeof(query), 0,
                                         reinterpret_cast<sockaddr*>(&from), &length);
        if (count >= 14 && std::memcmp(query, "PLAYROOMVR/1 ?", 14) == 0) {
            ::sendto(beacon_fd, beacon.data(), beacon.size(), 0,
                     reinterpret_cast<sockaddr*>(&from), length);
        }
    }
    ::close(beacon_fd);
    beacon_fd = -1;
}
