// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// TV mode: the picture a VR title shows on the TV (its "social screen") goes, H.264 encoded, to
// companion apps and browsers on the same Wi-Fi, and their gamepads come back as the players in
// front of the TV.
//
// Network (all on the local network, nothing leaves it):
//   UDP 47913  a beacon every second to the broadcast address, "PLAYROOMVR/1 <port> <name>", so
//              that companion apps find the headset without typing anything.
//   TCP 47914  HTTP: "/" is the web companion page, "/ws" a WebSocket that the page and the
//              Android companion app use alike.
//
// WebSocket messages, server to client (binary unless said otherwise):
//   0x01 u16 width, u16 height, u16 rate             the stream starts (or changes size)
//   0x02 u8 flags (1 = key frame), u64 time in µs, H.264 Annex B access unit
//   0x03 u64 time in µs, 20 ms of the game's sound: 16-bit little-endian stereo at 24 kHz
//   text {"type":"players",...}                      who plays as which player (see PlayersJson)
// client to server:
//   0x10 u8 count, then per gamepad: u8 id, u32 buttons (PS4 bit layout), u8 lx, ly, rx, ry,
//        l2, r2                                       the client's gamepads, 60 times a second
//   0x11 u8 key length, key, s8 player (0-3, -1 none) put a controller in a player's place
//   0x12 u8 id, u8 name length, name                 what a client gamepad is called
//   0x13                                              ask for a key frame now
//   0x14 u8 id length, id, u8 name length, name      who the client is for good (an id it
//                                                     keeps) and what the device is called:
//                                                     it keeps its player place
//   0x16 u8 player                                    move to another free player place
//
// Places: player 1 is the headset player's. Each client has one of players 2-4 (its place,
// the first free one when it connects, or the one it had before) and picks the controller
// that plays there: a free one paired to the headset, or one of its own. A client never
// changes another client's place. Text "you" messages say which place the client has.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "pad_state.h"

/// Turns NV12 pictures into H.264 access units (Annex B).
class TvEncoder {
public:
    struct Unit {
        std::vector<uint8_t> data;
        bool key{};
        bool config{}; ///< parameter sets only (SPS/PPS), to go before the next key frame
        int64_t time_us{};
    };
    virtual ~TvEncoder() = default;
    /// Sets the encoder up for pictures of this size. False if that is not possible.
    virtual bool Start(uint32_t width, uint32_t height, uint32_t rate, uint32_t bitrate) = 0;
    virtual void Stop() = 0;
    /// Hands over one NV12 picture (`width` bytes a row). Returns false when the encoder has no
    /// room for it right now (the picture is then dropped).
    virtual bool Encode(const uint8_t* nv12, int64_t time_us) = 0;
    /// Whatever came out since the last call, in order.
    virtual void Drain(std::vector<Unit>& out) = 0;
    /// The next picture is to be a key frame.
    virtual void RequestKeyFrame() = 0;
    /// Bits a second from here on (what the Wi-Fi manages).
    virtual void SetBitrate(uint32_t) {}

    /// The encoder of the platform (MediaCodec on Android).
    static std::unique_ptr<TvEncoder> Create();
};

class TvServer {
public:
    static constexpr uint16_t BeaconPort = 47913;
    static constexpr uint16_t HttpPort = 47914;
    static constexpr int Players = 4;

    TvServer();
    ~TvServer();

    /// Starts listening. `name` is what companions show for this headset.
    bool Start(const std::string& name, uint16_t port = HttpPort);
    void Stop();

    /// The page served at "/".
    void SetWebPage(std::string html);

    /// Whether anybody watches: the emulator only captures the TV picture then.
    bool Wanted() const {
        return viewers.load() > 0;
    }
    size_t Viewers() const {
        return viewers.load();
    }

    /// Called (on a server thread) whenever somebody starts or stops watching.
    void SetViewersChanged(std::function<void(size_t viewers)> callback);

    /// A TV picture from the emulator (NV12). Copied; encoded on the server's own thread.
    void SubmitPicture(const uint8_t* nv12, uint32_t width, uint32_t height);

    /// The game's sound for the TV: what one of its audio ports (any number, told apart by
    /// `port`) plays, 16-bit stereo at `rate`. Mixed and sent to every viewer as 24 kHz stereo
    /// (message 0x03: u64 microseconds, then the samples). Cheap when nobody watches.
    void SubmitAudio(int port, const int16_t* samples, size_t frames, uint32_t rate);
    /// The port is closed.
    void EndAudio(int port);
    static constexpr uint32_t AudioRate = 24000;

    // --- players ------------------------------------------------------------------------------

    /// A controller here (the headset player's, or a gamepad paired to the headset) says what
    /// it does. `key` names it for good ("headset", "quest:<id>"); new ones get the first free
    /// player, the headset player's controller player 1.
    void SetLocalController(const std::string& key, const std::string& name, const PadState& pad,
                            const std::string& device = "Quest");
    void RemoveController(const std::string& key);
    /// Puts a controller in a player's place (0-3), or takes it out of the game (-1). Whoever
    /// had that place gets the controller's old one.
    void Assign(const std::string& key, int player);

    /// Called whenever what a player presses changes: player 0-3, the state, and whether any
    /// controller plays as that player.
    using PadSink = std::function<void(int player, const PadState& pad, bool present)>;
    void SetPadSink(PadSink sink);

    /// What the headset player plays with, chosen before the game starts (only shown to the
    /// companions): 0 the gamepad, 1 the headset's controllers, 2 either.
    enum VrControls { VrGamepad = 0, VrTouch = 1, VrEither = 2 };
    void ShowVrControls(int controls);

    /// Where the players' places (each controller locked to the player it was put in) and the
    /// headset player's controls are kept between runs. Read at once.
    void SetStateFile(const std::string& path);

    /// Who plays as whom, for the web page, the apps and the headset's own menu.
    std::string PlayersJson();

private:
    struct Client;
    struct Controller {
        std::string key;
        std::string name;
        std::string device;
        int player{-1};
        PadState pad;
        bool remote{};
        std::chrono::steady_clock::time_point seen;
    };

    void AcceptLoop();
    void BeaconLoop();
    void EncodeLoop();
    void AudioLoop();
    void ServeClient(std::shared_ptr<Client> client);
    bool HandleHttp(Client& client, const std::string& request);
    void HandleMessage(Client& client, const uint8_t* data, size_t size, bool text);
    void Broadcast(const std::vector<uint8_t>& frame, bool video);
    void SendPlayers();
    void RouteLocked();
    int PlaceLocked(const std::string& key, bool headset, int seat);
    int SeatOfLocked(const std::string& prefix) const;
    int ClaimSeatLocked(const std::string& prefix, const std::string& device, int preferred);
    void ReleaseSeatLocked(const std::string& prefix);
    void SendYou(Client& client);
    void SaveStateLocked();
    void ExpireRemote();

    std::atomic<bool> running{};
    std::atomic<size_t> viewers{};
    int listen_fd{-1};
    int beacon_fd{-1};
    uint16_t port{HttpPort};
    std::string name;
    std::thread accept_thread;
    std::thread beacon_thread;
    std::thread encode_thread;
    std::thread audio_thread;
    struct AudioPort {
        std::deque<int16_t> samples; ///< stereo, at AudioRate
        double phase{};              ///< where resampling stands between two input frames
        int16_t last[2]{};
    };
    std::mutex audio_mutex;
    std::map<int, AudioPort> audio_ports;

    std::mutex page_mutex;
    std::string page;

    std::mutex clients_mutex;
    std::vector<std::shared_ptr<Client>> clients;
    uint32_t next_client_id{1};

    // The newest picture, waiting for the encoder.
    std::mutex picture_mutex;
    std::vector<uint8_t> picture;
    uint32_t picture_width{};
    uint32_t picture_height{};
    bool picture_new{};
    std::atomic<bool> key_wanted{};
    /// A client had pictures dropped because the Wi-Fi did not take them in time: the stream
    /// is to get lighter.
    std::atomic<bool> congested{};
    std::mutex config_mutex;
    std::vector<uint8_t> config; ///< parameter sets of the stream, for clients that join late
    uint32_t stream_width{};
    uint32_t stream_height{};

    std::mutex players_mutex;
    std::map<std::string, Controller> controllers;
    std::array<PadState, Players> sent_pads{};
    std::array<bool, Players> sent_present{};
    /// The player each controller that ever played here is locked to (-1: not playing).
    std::map<std::string, int> locks;
    /// Which client has each player's place (its key prefix; player 1's is the headset's),
    /// what that client is called, and the place each client had last.
    std::array<std::string, Players> seat_owner{"headset"};
    std::array<std::string, Players> seat_name{"VR player"};
    std::map<std::string, int> seat_locks;
    int vr_controls{VrGamepad};
    std::string state_path;
    PadSink sink;
    std::mutex viewers_mutex;
    std::function<void(size_t)> viewers_changed;
    void NoteViewers();
};
