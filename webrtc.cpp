#include <macros.h>
#include <wide.h>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <vector>

#include <rtc/rtc.h>

// WebRTC data channels, exposed the same way the websocket above is: libdatachannel calls back
// on its own threads, everything lands in a queue behind a mutex, and the host polls. Nothing
// calls into managed code, which is the whole reason this lives in the sidecar.
//
// Signalling is non-trickle on purpose. The host waits for rtc_local_ready, sends one complete
// SDP with its candidates already in it, and the far side answers the same way. Trickle would
// shave a second off connection setup and cost a candidate-ordering protocol on the website;
// take it later if setup latency ever matters.

namespace {

// a few seconds of 30 Hz motion; past that the host is not consuming and the backlog is stale
const size_t MaxQueued = 256;

struct Peer {
    int pc = -1;
    int dc = -1;
    bool offerer = false;

    std::mutex lock;
    std::queue<std::string> messages;
    std::string local_sdp;
    std::string local_type;
    std::string error;

    // One per export rather than one global: the callbacks own the fields above, and two peers
    // polled in the same frame would otherwise hand back pointers into each other's answers.
    std::string sdp_out;
    std::string type_out;
    std::string message_out;

    // read without the lock by the pollers, so they are atomic rather than guarded
    std::atomic<int> state;
    std::atomic<int> gathering;
    std::atomic<bool> open;

    Peer() : state(RTC_NEW), gathering(RTC_GATHERING_NEW), open(false) {}
};

std::mutex peers_mutex;
std::map<int, std::shared_ptr<Peer> > peers;      // our handle -> peer
std::map<int, int> peer_by_pc;                    // libdatachannel pc -> our handle
std::map<int, int> peer_by_dc;                    // libdatachannel dc -> our handle
int next_handle = 1;
std::string rtc_error;
std::string rtc_error_out;
bool logger_started = false;

std::shared_ptr<Peer> find(const int handle) {
    std::lock_guard<std::mutex> guard(peers_mutex);
    const std::map<int, std::shared_ptr<Peer> >::iterator found = peers.find(handle);
    return found == peers.end() ? std::shared_ptr<Peer>() : found->second;
}

std::shared_ptr<Peer> find_by_pc(const int pc) {
    std::lock_guard<std::mutex> guard(peers_mutex);
    const std::map<int, int>::iterator mapped = peer_by_pc.find(pc);
    if (mapped == peer_by_pc.end()) {
        return std::shared_ptr<Peer>();
    }

    const std::map<int, std::shared_ptr<Peer> >::iterator found = peers.find(mapped->second);
    return found == peers.end() ? std::shared_ptr<Peer>() : found->second;
}

std::shared_ptr<Peer> find_by_dc(const int dc) {
    std::lock_guard<std::mutex> guard(peers_mutex);
    const std::map<int, int>::iterator mapped = peer_by_dc.find(dc);
    if (mapped == peer_by_dc.end()) {
        return std::shared_ptr<Peer>();
    }

    const std::map<int, std::shared_ptr<Peer> >::iterator found = peers.find(mapped->second);
    return found == peers.end() ? std::shared_ptr<Peer>() : found->second;
}

void fail(const std::string& message) {
    std::lock_guard<std::mutex> guard(peers_mutex);
    rtc_error = message;
}

void RTC_API on_description(int pc, const char* sdp, const char* type, void*) {
    const std::shared_ptr<Peer> peer = find_by_pc(pc);
    if (!peer) {
        return;
    }

    std::lock_guard<std::mutex> guard(peer->lock);
    peer->local_sdp = sdp == nullptr ? "" : sdp;
    peer->local_type = type == nullptr ? "" : type;
}

void RTC_API on_gathering(int pc, rtcGatheringState state, void*) {
    const std::shared_ptr<Peer> peer = find_by_pc(pc);
    if (!peer) {
        return;
    }

    peer->gathering.store(static_cast<int>(state));
    if (state != RTC_GATHERING_COMPLETE) {
        return;
    }

    // The description callback fires when the local description is *set*, which is before ICE
    // has found anything -- that copy has no candidates in it and a peer given it can never
    // connect. Re-reading the description once gathering is done is the whole of non-trickle.
    const int size = rtcGetLocalDescription(pc, nullptr, 0);
    if (size <= 0) {
        return;
    }

    std::vector<char> buffer(size + 1, 0);
    if (rtcGetLocalDescription(pc, &buffer[0], size + 1) < 0) {
        return;
    }

    std::lock_guard<std::mutex> guard(peer->lock);
    peer->local_sdp = &buffer[0];
}

void RTC_API on_state(int pc, rtcState state, void*) {
    const std::shared_ptr<Peer> peer = find_by_pc(pc);
    if (peer) {
        peer->state.store(static_cast<int>(state));
    }
}

void bind_channel(const std::shared_ptr<Peer>& peer, int dc);

void RTC_API on_data_channel(int pc, int dc, void*) {
    const std::shared_ptr<Peer> peer = find_by_pc(pc);
    if (peer) {
        bind_channel(peer, dc);
    }
}

void RTC_API on_open(int dc, void*) {
    const std::shared_ptr<Peer> peer = find_by_dc(dc);
    if (peer) {
        peer->open.store(true);
    }
}

void RTC_API on_closed(int dc, void*) {
    const std::shared_ptr<Peer> peer = find_by_dc(dc);
    if (peer) {
        peer->open.store(false);
    }
}

void RTC_API on_error(int dc, const char* error, void*) {
    const std::shared_ptr<Peer> peer = find_by_dc(dc);
    if (peer && error != nullptr) {
        std::lock_guard<std::mutex> guard(peer->lock);
        peer->error = error;
    }
}

// size is negative for a text message and its length for a binary one, which is the only way
// the two are told apart here. Motion packets are binary; anything text is a protocol message.
void RTC_API on_message(int dc, const char* message, int size, void*) {
    const std::shared_ptr<Peer> peer = find_by_dc(dc);
    if (!peer || message == nullptr) {
        return;
    }

    const int length = size < 0 ? static_cast<int>(strlen(message)) : size;
    std::lock_guard<std::mutex> guard(peer->lock);
    // A host that stops polling must not grow this without bound. Motion is latest-wins, so the
    // oldest packet is the right one to lose -- the queue is a jitter buffer, not a log.
    while (peer->messages.size() >= MaxQueued) {
        peer->messages.pop();
    }

    peer->messages.emplace(message, length);
}

void bind_channel(const std::shared_ptr<Peer>& peer, const int dc) {
    {
        std::lock_guard<std::mutex> guard(peers_mutex);
        peer->dc = dc;
        // the peer already knows its pc, and pc -> handle is already mapped
        const std::map<int, int>::iterator handle = peer_by_pc.find(peer->pc);
        if (handle != peer_by_pc.end()) {
            peer_by_dc[dc] = handle->second;
        }
    }

    rtcSetOpenCallback(dc, on_open);
    rtcSetClosedCallback(dc, on_closed);
    rtcSetErrorCallback(dc, on_error);
    rtcSetMessageCallback(dc, on_message);

    // An answerer is handed its channel by the data-channel callback, and that channel may
    // already be open -- in which case the open callback just registered never fires and the
    // peer sits there believing it is still connecting. Whether it does is a race, which is
    // why a localhost test can pass and two real machines hang.
    if (rtcIsOpen(dc)) {
        peer->open.store(true);
    }
}

}  // namespace

// Comma-separated STUN/TURN urls, or null for none. Safe to call more than once.
C_DLLEXPORT int rtc_create(const int offerer, const char* ice_servers) {
    if (!logger_started) {
        logger_started = true;
        rtcInitLogger(RTC_LOG_ERROR, nullptr);
    }

    std::vector<std::string> servers;
    if (ice_servers != nullptr) {
        std::string all(ice_servers);
        size_t start = 0;
        while (start <= all.size()) {
            const size_t comma = all.find(',', start);
            const std::string one = all.substr(
                start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!one.empty()) {
                servers.push_back(one);
            }

            if (comma == std::string::npos) {
                break;
            }

            start = comma + 1;
        }
    }

    std::vector<const char*> urls;
    for (size_t i = 0; i < servers.size(); i++) {
        urls.push_back(servers[i].c_str());
    }

    rtcConfiguration config;
    memset(&config, 0, sizeof(config));
    config.iceServers = urls.empty() ? nullptr : &urls[0];
    config.iceServersCount = static_cast<int>(urls.size());

    const int pc = rtcCreatePeerConnection(&config);
    if (pc < 0) {
        fail("rtcCreatePeerConnection failed");
        return 0;
    }

    std::shared_ptr<Peer> peer(new Peer());
    peer->pc = pc;
    peer->offerer = offerer != 0;

    int handle;
    {
        std::lock_guard<std::mutex> guard(peers_mutex);
        handle = next_handle++;
        peers[handle] = peer;
        peer_by_pc[pc] = handle;
    }

    rtcSetLocalDescriptionCallback(pc, on_description);
    rtcSetGatheringStateChangeCallback(pc, on_gathering);
    rtcSetStateChangeCallback(pc, on_state);
    rtcSetDataChannelCallback(pc, on_data_channel);

    // The offerer opens the channel, which is what starts negotiation; the answerer waits for
    // it to arrive. Unordered and zero retransmits: motion is a stream of latest-wins snapshots,
    // and a late packet is worth less than the one behind it.
    if (peer->offerer) {
        rtcDataChannelInit init;
        memset(&init, 0, sizeof(init));
        init.reliability.unordered = true;
        init.reliability.maxRetransmits = 0;
        const int dc = rtcCreateDataChannelEx(pc, "ghosts", &init);
        if (dc < 0) {
            fail("rtcCreateDataChannel failed");
        } else {
            bind_channel(peer, dc);
        }
    }

    return handle;
}

C_DLLEXPORT int rtc_create_w(const int offerer, const char16_t* ice_servers) {
    return rtc_create(offerer, ice_servers == nullptr ? nullptr : utf8(ice_servers).c_str());
}

// 1 once gathering has finished and rtc_local_description is the complete offer or answer.
C_DLLEXPORT int rtc_local_ready(const int handle) {
    const std::shared_ptr<Peer> peer = find(handle);
    if (!peer) {
        return 0;
    }

    if (peer->gathering.load() != RTC_GATHERING_COMPLETE) {
        return 0;
    }

    std::lock_guard<std::mutex> guard(peer->lock);
    return peer->local_sdp.empty() ? 0 : 1;
}

// Valid until the next call to this export.
C_DLLEXPORT const char* rtc_local_description(const int handle, int* length) {
    const std::shared_ptr<Peer> peer = find(handle);
    if (!peer) {
        *length = 0;
        return nullptr;
    }

    std::lock_guard<std::mutex> guard(peer->lock);
    peer->sdp_out = peer->local_sdp;
    *length = static_cast<int>(peer->sdp_out.length());
    return peer->sdp_out.c_str();
}

C_DLLEXPORT const char* rtc_local_type(const int handle, int* length) {
    const std::shared_ptr<Peer> peer = find(handle);
    if (!peer) {
        *length = 0;
        return nullptr;
    }

    std::lock_guard<std::mutex> guard(peer->lock);
    peer->type_out = peer->local_type;
    *length = static_cast<int>(peer->type_out.length());
    return peer->type_out.c_str();
}

// Feeding an answerer the offer is also what makes it produce its answer -- libdatachannel does
// that itself and leaves signalling back at stable, so asking for the answer afterwards fails
// with "unexpected local description type answer in signaling state stable".
C_DLLEXPORT int rtc_set_remote(const int handle, const char* type, const char* sdp) {
    const std::shared_ptr<Peer> peer = find(handle);
    if (!peer || sdp == nullptr) {
        return -1;
    }

    const int result = rtcSetRemoteDescription(peer->pc, sdp, type);
    if (result < 0) {
        fail("rtcSetRemoteDescription failed");
        return result;
    }

    return 0;
}

C_DLLEXPORT int rtc_set_remote_w(const int handle, const char16_t* type, const char16_t* sdp) {
    if (sdp == nullptr) {
        return -1;
    }

    return rtc_set_remote(handle, type == nullptr ? nullptr : utf8(type).c_str(), utf8(sdp).c_str());
}

// libdatachannel's rtcState: 0 new, 1 connecting, 2 connected, 3 disconnected, 4 failed,
// 5 closed. The data channel being open is a separate question -- see rtc_is_open.
C_DLLEXPORT int rtc_state(const int handle) {
    const std::shared_ptr<Peer> peer = find(handle);
    return peer ? peer->state.load() : -1;
}

C_DLLEXPORT int rtc_is_open(const int handle) {
    const std::shared_ptr<Peer> peer = find(handle);
    return peer && peer->open.load() ? 1 : 0;
}

C_DLLEXPORT int rtc_send(const int handle, const char* data, const int length) {
    const std::shared_ptr<Peer> peer = find(handle);
    if (!peer || data == nullptr) {
        return -1;
    }

    const int dc = peer->dc;
    if (dc < 0 || !peer->open.load()) {
        return -2;
    }

    return rtcSendMessage(dc, data, length);
}

C_DLLEXPORT int rtc_has_message(const int handle) {
    const std::shared_ptr<Peer> peer = find(handle);
    if (!peer) {
        return 0;
    }

    std::lock_guard<std::mutex> guard(peer->lock);
    return peer->messages.empty() ? 0 : 1;
}

// Valid until rtc_pop_message or the next call to this export.
C_DLLEXPORT const char* rtc_get_message(const int handle, int* length) {
    const std::shared_ptr<Peer> peer = find(handle);
    if (!peer) {
        *length = 0;
        return nullptr;
    }

    std::lock_guard<std::mutex> guard(peer->lock);
    if (peer->messages.empty()) {
        *length = 0;
        return nullptr;
    }

    peer->message_out = peer->messages.front();
    *length = static_cast<int>(peer->message_out.length());
    return peer->message_out.c_str();
}

C_DLLEXPORT void rtc_pop_message(const int handle) {
    const std::shared_ptr<Peer> peer = find(handle);
    if (!peer) {
        return;
    }

    std::lock_guard<std::mutex> guard(peer->lock);
    if (!peer->messages.empty()) {
        peer->messages.pop();
    }
}

C_DLLEXPORT void rtc_close(const int handle) {
    const std::shared_ptr<Peer> peer = find(handle);
    if (!peer) {
        return;
    }

    if (peer->dc >= 0) {
        rtcClose(peer->dc);
    }

    if (peer->pc >= 0) {
        rtcClosePeerConnection(peer->pc);
    }
}

C_DLLEXPORT void rtc_release(const int handle) {
    std::shared_ptr<Peer> peer = find(handle);
    if (!peer) {
        return;
    }

    if (peer->dc >= 0) {
        rtcDeleteDataChannel(peer->dc);
    }

    if (peer->pc >= 0) {
        rtcDeletePeerConnection(peer->pc);
    }

    std::lock_guard<std::mutex> guard(peers_mutex);
    peer_by_dc.erase(peer->dc);
    peer_by_pc.erase(peer->pc);
    peers.erase(handle);
}

C_DLLEXPORT const char* rtc_last_error(int* length) {
    {
        std::lock_guard<std::mutex> guard(peers_mutex);
        rtc_error_out = rtc_error;
    }

    *length = static_cast<int>(rtc_error_out.length());
    return rtc_error_out.c_str();
}
