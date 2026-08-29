// A second player, so ghost multiplayer can be tested without a second machine.
//
//   ghostmock <url> <game> <player> [--delay ms] [--ca cacert.pem]
//   ghostmock ws://localhost:8080 42 90
//
// It joins the game's ghost roster over the same websocket the dll uses, does the same
// handshake, and then echoes every packet it receives back after a delay -- so the game draws a
// ghost of the player as they were a second ago. Run several with different player ids for a
// crowd. The result is legible at a glance: if the ghosts copy you a second late, the whole path
// works, handshake through DTLS through the data channel.
//
// Player ids are not checked by the server, so pick ones above the real players. The lowest id
// in the roster hosts, and a mock that ends up hosting offers rather than answers -- which is
// worth doing at least once, since the two directions fail differently.
//
// It links against the built sidecar, so it drives the same exports the game binds rather than a
// reimplementation of them.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <thread>
#include <vector>

extern "C" {
__declspec(dllimport) void initialize_network();
__declspec(dllimport) void finalize_network();
__declspec(dllimport) void set_url(const char* url);
__declspec(dllimport) void set_ca_file(const char* path);
__declspec(dllimport) void set_auto_reconnect(bool enabled);
__declspec(dllimport) void start();
__declspec(dllimport) void stop();
__declspec(dllimport) void send_text(const char* data);
__declspec(dllimport) int get_state();
__declspec(dllimport) int get_open_count();
__declspec(dllimport) const char* get_last_error(int* length);
__declspec(dllimport) bool has_pending_message();
__declspec(dllimport) const char* get_pending_message(int* length);
__declspec(dllimport) void pop_pending_message();

__declspec(dllimport) int rtc_create(int offerer, const char* ice_servers);
__declspec(dllimport) int rtc_local_ready(int handle);
__declspec(dllimport) const char* rtc_local_description(int handle, int* length);
__declspec(dllimport) const char* rtc_local_type(int handle, int* length);
__declspec(dllimport) int rtc_set_remote(int handle, const char* type, const char* sdp);
__declspec(dllimport) int rtc_state(int handle);
__declspec(dllimport) int rtc_is_open(int handle);
__declspec(dllimport) int rtc_send(int handle, const char* data, int length);
__declspec(dllimport) int rtc_has_message(int handle);
__declspec(dllimport) const char* rtc_get_message(int handle, int* length);
__declspec(dllimport) void rtc_pop_message(int handle);
__declspec(dllimport) void rtc_close(int handle);
__declspec(dllimport) void rtc_release(int handle);
__declspec(dllimport) const char* rtc_last_error(int* length);
}

namespace {

const char* kIce = "stun:stun.l.google.com:19302";

const int kSocketOpen = 1;

// The dll gives up on a silent handshake after this long, and so should a mock: a lost
// description is otherwise permanent, since non-trickle has nothing to acknowledge.
const long long kRetryAfterMs = 15000;

const char* kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Encode(const std::string& in) {
    std::string out;
    int value = 0;
    int bits = -6;
    for (unsigned char c : in) {
        value = (value << 8) + c;
        bits += 8;
        while (bits >= 0) {
            out.push_back(kAlphabet[(value >> bits) & 0x3F]);
            bits -= 6;
        }
    }

    if (bits > -6) {
        out.push_back(kAlphabet[((value << 8) >> (bits + 8)) & 0x3F]);
    }

    while (out.size() % 4) {
        out.push_back('=');
    }

    return out;
}

std::string Decode(const std::string& in) {
    std::vector<int> table(256, -1);
    for (int i = 0; i < 64; i++) {
        table[static_cast<unsigned char>(kAlphabet[i])] = i;
    }

    std::string out;
    int value = 0;
    int bits = -8;
    for (unsigned char c : in) {
        if (table[c] == -1) {
            continue;  // whitespace and padding both land here
        }

        value = (value << 6) + table[c];
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<char>((value >> bits) & 0xFF));
            bits -= 8;
        }
    }

    return out;
}

void Nap(const int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

long long Now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct Held {
    long long due;
    std::string packet;
};

struct Link {
    int pid = 0;
    int handle = 0;
    bool offering = false;
    bool sent = false;
    bool announced = false;
    long long since = 0;
    int in = 0;
    int out = 0;
    std::deque<Held> queue;
};

int me = 0;
int delay_ms = 1000;
std::vector<Link> links;

int Find(const int pid) {
    for (size_t i = 0; i < links.size(); i++) {
        if (links[i].pid == pid) {
            return static_cast<int>(i);
        }
    }

    return -1;
}

void Drop(Link& link) {
    rtc_close(link.handle);
    rtc_release(link.handle);
}

void DropAll() {
    for (Link& link : links) {
        Drop(link);
    }

    links.clear();
}

int Open(const int pid, const bool offering) {
    const int handle = rtc_create(offering ? 1 : 0, kIce);
    if (handle == 0) {
        int length = 0;
        printf("could not create a peer for %d: %s\n", pid, rtc_last_error(&length));
        return -1;
    }

    Link link;
    link.pid = pid;
    link.handle = handle;
    link.offering = offering;
    link.since = Now();
    links.push_back(link);
    printf("%s %d, handle %d\n", offering ? "offering to" : "answering", pid, handle);
    return static_cast<int>(links.size()) - 1;
}

// "ghosts:<host>:<pids>" -- who is here and who offers. The lowest id hosts, and only the host
// offers, so two mocks in a game with a real player never link to each other.
void OnRoster(const std::string& body) {
    const size_t sep = body.find(':');
    if (sep == std::string::npos) {
        return;
    }

    const int host = atoi(body.substr(0, sep).c_str());
    std::vector<int> present;
    std::string field;
    const std::string list = body.substr(sep + 1) + ",";
    for (const char c : list) {
        if (c == ',') {
            if (!field.empty()) {
                present.push_back(atoi(field.c_str()));
            }

            field.clear();
        } else {
            field.push_back(c);
        }
    }

    printf("roster: host %d, %d player(s)\n", host, static_cast<int>(present.size()));

    for (size_t i = links.size(); i > 0; i--) {
        Link& link = links[i - 1];
        bool still_here = false;
        for (const int pid : present) {
            still_here = still_here || pid == link.pid;
        }

        if (!still_here) {
            printf("peer %d left\n", link.pid);
            Drop(link);
            links.erase(links.begin() + (i - 1));
        }
    }

    if (host != me) {
        return;
    }

    for (const int pid : present) {
        if (pid != me && Find(pid) < 0) {
            Open(pid, true);
        }
    }
}

// "ghost:<from>:<type>|<b64>" -- one description from one player, relayed verbatim.
void OnDescription(const std::string& body) {
    const size_t sep = body.find(':');
    if (sep == std::string::npos) {
        printf("description with no sender, dropped\n");
        return;
    }

    const int from = atoi(body.substr(0, sep).c_str());
    const std::string payload = body.substr(sep + 1);
    const size_t bar = payload.find('|');
    if (bar == std::string::npos) {
        printf("description from %d has no type, dropped\n", from);
        return;
    }

    const std::string type = payload.substr(0, bar);
    const std::string sdp = Decode(payload.substr(bar + 1));
    printf("got %s from %d, %d chars\n", type.c_str(), from, static_cast<int>(payload.size()));

    int at = Find(from);
    if (type == "offer") {
        // an offer replaces whatever we had for them: they have restarted their side
        if (at >= 0) {
            Drop(links[at]);
            links.erase(links.begin() + at);
        }

        at = Open(from, false);
    }

    if (at < 0) {
        printf("%s from %d with no peer waiting\n", type.c_str(), from);
        return;
    }

    if (rtc_set_remote(links[at].handle, type.c_str(), sdp.c_str()) < 0) {
        int length = 0;
        printf("their %s was rejected: %s\n", type.c_str(), rtc_last_error(&length));
    }
}

void OnFrame(const std::string& frame) {
    const size_t sep = frame.find(':');
    if (sep == std::string::npos) {
        return;
    }

    const std::string kind = frame.substr(0, sep);
    const std::string body = frame.substr(sep + 1);
    if (kind == "ghosts") {
        OnRoster(body);
    } else if (kind == "ghost") {
        OnDescription(body);
    } else if (kind == "err") {
        printf("server said err:%s\n", body.c_str());
    }
}

// A description is only worth sending once ICE has finished: non-trickle means one string each
// way and no candidate plumbing.
void Announce(Link& link) {
    if (link.sent || !rtc_local_ready(link.handle)) {
        return;
    }

    link.sent = true;
    int length = 0;
    const char* sdp = rtc_local_description(link.handle, &length);
    const std::string description(sdp == nullptr ? "" : sdp, length);
    int type_length = 0;
    const char* type = rtc_local_type(link.handle, &type_length);
    const std::string kind = type == nullptr || type_length == 0
                                 ? std::string(link.offering ? "offer" : "answer")
                                 : std::string(type, type_length);
    const std::string frame = "ghost:" + std::to_string(link.pid) + ":" + kind + "|" +
                              Encode(description);
    send_text(frame.c_str());
    printf("sent %s to %d, %d bytes of sdp\n", kind.c_str(), link.pid, length);
}

void Pump(Link& link) {
    while (rtc_has_message(link.handle)) {
        int length = 0;
        const char* message = rtc_get_message(link.handle, &length);
        if (message != nullptr && length > 0) {
            Held held;
            held.due = Now() + delay_ms;
            held.packet.assign(message, length);
            link.queue.push_back(held);
            link.in++;
        }

        rtc_pop_message(link.handle);
    }

    const long long now = Now();
    while (!link.queue.empty() && link.queue.front().due <= now) {
        rtc_send(link.handle, link.queue.front().packet.c_str(),
                 static_cast<int>(link.queue.front().packet.size()));
        link.queue.pop_front();
        link.out++;
    }
}

}  // namespace

int main(int argc, char** argv) {
    // this is a progress log first and a program second, so never let it sit in a buffer
    setvbuf(stdout, nullptr, _IONBF, 0);

    if (argc < 4) {
        printf("usage: ghostmock <url> <game> <player> [--delay ms] [--ca cacert.pem]\n"
               "   eg: ghostmock ws://localhost:8080 42 90\n");
        return 1;
    }

    std::string base = argv[1];
    const int game = atoi(argv[2]);
    me = atoi(argv[3]);
    const char* ca = nullptr;
    for (int i = 4; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--delay") == 0) {
            delay_ms = atoi(argv[i + 1]);
        } else if (strcmp(argv[i], "--ca") == 0) {
            ca = argv[i + 1];
        }
    }

    if (base.find("://") == std::string::npos) {
        base = "ws://" + base;
    }

    while (!base.empty() && base[base.size() - 1] == '/') {
        base.erase(base.size() - 1);
    }

    const std::string url = base + "/netcode/game/" + std::to_string(game) + "/player/" +
                            std::to_string(me) + "/ws";
    printf("connecting to %s\n", url.c_str());

    initialize_network();
    if (ca != nullptr) {
        set_ca_file(ca);
    }

    set_auto_reconnect(true);
    set_url(url.c_str());
    start();

    int announced_open = 0;
    long long reported = 0;
    while (true) {
        // The roster lives on the connection, so a socket that reconnects has never been told
        // anything and every peer behind it is gone.
        const int opens = get_open_count();
        if (opens != announced_open && get_state() == kSocketOpen) {
            announced_open = opens;
            DropAll();
            send_text("ghosts:1");
            printf("socket open, joined as player %d in game %d\n", me, game);
        }

        while (has_pending_message()) {
            int length = 0;
            const char* frame = get_pending_message(&length);
            const std::string copy(frame == nullptr ? "" : frame, length);
            pop_pending_message();
            OnFrame(copy);
        }

        const long long now = Now();
        for (size_t i = links.size(); i > 0; i--) {
            Link& link = links[i - 1];
            if (!link.announced && rtc_is_open(link.handle)) {
                link.announced = true;
                printf("channel open to %d\n", link.pid);
            }

            // Only the offerer can restart a handshake; the answerer's link is replaced when the
            // next offer arrives.
            if (!link.announced && now - link.since > kRetryAfterMs) {
                const int pid = link.pid;
                const bool offering = link.offering;
                printf("peer %d never connected, state %d; %s\n", pid, rtc_state(link.handle),
                       offering ? "retrying" : "dropping and waiting for an offer");
                Drop(link);
                links.erase(links.begin() + (i - 1));
                if (offering) {
                    Open(pid, true);
                }

                continue;
            }

            Announce(link);
            Pump(link);
        }

        if (now - reported > 5000) {
            reported = now;
            printf("-- socket %d, %d peer(s)", get_state(), static_cast<int>(links.size()));
            for (const Link& link : links) {
                printf(" | %d: state %d in %d out %d held %d", link.pid, rtc_state(link.handle),
                       link.in, link.out, static_cast<int>(link.queue.size()));
            }

            printf("\n");
        }

        Nap(5);
    }
}
