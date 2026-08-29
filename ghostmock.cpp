// A second peer, so the ghost link can be tested without a second machine.
//
//   ghostmock join    take the game's offer off the clipboard, put an answer back
//   ghostmock host    put an offer on the clipboard, wait for the game's answer
//
// Either way it then echoes every packet it receives back after a delay, so the game draws a
// ghost of the player as they were a second ago. That exercises the whole path -- handshake in
// both directions, DTLS, the data channel, and real packets between two processes -- and the
// result is legible at a glance: if the ghost copies you a second late, everything works.
//
// It links against the built sidecar, so it drives the same exports the game does rather than a
// reimplementation of them.

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <deque>
#include <string>
#include <thread>
#include <vector>

extern "C" {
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
__declspec(dllimport) const char* rtc_last_error(int* length);
}

namespace {

const char* kIce = "stun:stun.l.google.com:19302";
const int kDelayMs = 1000;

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

std::string ReadClipboard() {
    if (!OpenClipboard(nullptr)) {
        return "";
    }

    std::string text;
    const HANDLE data = GetClipboardData(CF_TEXT);
    if (data != nullptr) {
        const char* locked = static_cast<const char*>(GlobalLock(data));
        if (locked != nullptr) {
            text = locked;
            GlobalUnlock(data);
        }
    }

    CloseClipboard();
    return text;
}

bool WriteClipboard(const std::string& text) {
    if (!OpenClipboard(nullptr)) {
        return false;
    }

    EmptyClipboard();
    const HGLOBAL block = GlobalAlloc(GMEM_MOVEABLE, text.size() + 1);
    if (block == nullptr) {
        CloseClipboard();
        return false;
    }

    memcpy(GlobalLock(block), text.c_str(), text.size() + 1);
    GlobalUnlock(block);
    SetClipboardData(CF_TEXT, block);
    CloseClipboard();
    return true;
}

void Sleep(const int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

long long Now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string WaitForLocal(const int peer) {
    for (int i = 0; i < 300; i++) {
        if (rtc_local_ready(peer)) {
            int length = 0;
            const char* sdp = rtc_local_description(peer, &length);
            return std::string(sdp == nullptr ? "" : sdp, length);
        }

        Sleep(100);
    }

    return "";
}

// Anything that base64-decodes to an SDP. Polled because the far side pastes when it pastes.
std::string WaitForClipboardSdp(const std::string& ignore) {
    printf("waiting for the other side's description on the clipboard...\n");
    for (int i = 0; i < 6000; i++) {
        const std::string raw = ReadClipboard();
        if (!raw.empty() && raw != ignore) {
            const std::string sdp = Decode(raw);
            if (sdp.find("v=0") != std::string::npos) {
                return sdp;
            }
        }

        Sleep(100);
    }

    return "";
}

struct Held {
    long long due;
    std::string packet;
};

void Echo(const int peer) {
    printf("connected. echoing every packet back %d ms late -- ctrl+c to stop.\n", kDelayMs);
    std::deque<Held> queue;
    long long reported = 0;
    int in = 0;
    int out = 0;

    while (true) {
        while (rtc_has_message(peer)) {
            int length = 0;
            const char* message = rtc_get_message(peer, &length);
            if (message != nullptr && length > 0) {
                Held held;
                held.due = Now() + kDelayMs;
                held.packet.assign(message, length);
                queue.push_back(held);
                in++;
            }

            rtc_pop_message(peer);
        }

        const long long now = Now();
        while (!queue.empty() && queue.front().due <= now) {
            rtc_send(peer, queue.front().packet.c_str(),
                     static_cast<int>(queue.front().packet.size()));
            queue.pop_front();
            out++;
        }

        if (now - reported > 2000) {
            reported = now;
            printf("  in %d  out %d  held %d  state %d\n", in, out,
                   static_cast<int>(queue.size()), rtc_state(peer));
        }

        if (!rtc_is_open(peer) && in > 0) {
            printf("channel closed. in %d, out %d.\n", in, out);
            return;
        }

        Sleep(5);
    }
}

}  // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode != "join" && mode != "host") {
        printf("usage: ghostmock join | ghostmock host\n");
        return 1;
    }

    const bool offering = mode == "host";
    const int peer = rtc_create(offering ? 1 : 0, kIce);
    if (peer == 0) {
        int length = 0;
        printf("could not create a peer: %s\n", rtc_last_error(&length));
        return 1;
    }

    if (offering) {
        const std::string offer = WaitForLocal(peer);
        if (offer.empty()) {
            printf("gave up waiting for ICE\n");
            return 1;
        }

        const std::string encoded = Encode(offer);
        WriteClipboard(encoded);
        printf("offer on the clipboard (%d chars). In the game press Alt+2, then Alt+3 is not\n"
               "needed -- the game answers and this side picks it up.\n",
               static_cast<int>(encoded.size()));

        const std::string answer = WaitForClipboardSdp(encoded);
        if (answer.empty()) {
            printf("no answer arrived\n");
            return 1;
        }

        rtc_set_remote(peer, "answer", answer.c_str());
    } else {
        const std::string offer = WaitForClipboardSdp("");
        if (offer.empty()) {
            printf("no offer arrived\n");
            return 1;
        }

        if (rtc_set_remote(peer, "offer", offer.c_str()) < 0) {
            int length = 0;
            printf("their offer was rejected: %s\n", rtc_last_error(&length));
            return 1;
        }

        const std::string answer = WaitForLocal(peer);
        if (answer.empty()) {
            printf("gave up waiting for ICE\n");
            return 1;
        }

        const std::string encoded = Encode(answer);
        WriteClipboard(encoded);
        printf("answer on the clipboard (%d chars). In the game press Alt+3.\n",
               static_cast<int>(encoded.size()));
    }

    for (int i = 0; i < 400 && !rtc_is_open(peer); i++) {
        Sleep(50);
    }

    if (!rtc_is_open(peer)) {
        printf("never opened. state %d\n", rtc_state(peer));
        rtc_close(peer);
        return 1;
    }

    Echo(peer);
    rtc_close(peer);
    return 0;
}
