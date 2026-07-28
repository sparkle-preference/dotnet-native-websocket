#include <macros.h>
#include <mutex>
#include <queue>
#include <string>

#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocket.h>

ix::WebSocket websocket;

// IXWebSocket's receive thread writes this state from the message callback;
// the host application reads it through the exports below. Everything shared
// is guarded by state_mutex. The pointers returned by get_pending_message and
// get_last_error stay valid until the next call to the same export (or
// pop_pending_message), and the exports must be called from a single polling
// thread.
std::mutex state_mutex;
std::queue<std::string> message_queue;
std::string last_error;
std::string last_error_out;
int open_count = 0;
int error_count = 0;
int close_count = 0;

C_DLLEXPORT void initialize_network() { ix::initNetSystem(); }

C_DLLEXPORT void finalize_network() { ix::uninitNetSystem(); }

C_DLLEXPORT void set_url(const char* url) { websocket.setUrl(url); }

// mbedtls does not use the OS certificate store; point this at a PEM CA
// bundle before start() so wss:// peers can be verified.
C_DLLEXPORT void set_ca_file(const char* path) {
    ix::SocketTLSOptions tls_options;
    tls_options.caFile = path;
    websocket.setTLSOptions(tls_options);
}

C_DLLEXPORT void set_ping_interval(const int seconds) { websocket.setPingInterval(seconds); }

C_DLLEXPORT void set_auto_reconnect(const bool enabled) {
    if (enabled) {
        websocket.enableAutomaticReconnection();
    } else {
        websocket.disableAutomaticReconnection();
    }
}

C_DLLEXPORT void start() {
    // register the callback before starting so the Open event (and any
    // messages racing it) can't be missed
    websocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        std::lock_guard<std::mutex> lock(state_mutex);
        if (msg->type == ix::WebSocketMessageType::Message) {
            message_queue.emplace(msg->str);
        } else if (msg->type == ix::WebSocketMessageType::Open) {
            open_count++;
        } else if (msg->type == ix::WebSocketMessageType::Error) {
            error_count++;
            last_error = msg->errorInfo.reason;
        } else if (msg->type == ix::WebSocketMessageType::Close) {
            close_count++;
            if (!msg->closeInfo.reason.empty()) {
                last_error = "closed: " + msg->closeInfo.reason;
            }
        }
    });
    websocket.start();
}

C_DLLEXPORT void send_text(const char* data) { websocket.sendText(data); }

C_DLLEXPORT void send_binary(const char* data, const int length) {
    websocket.sendBinary(std::string(data, length));
}

C_DLLEXPORT void stop() { websocket.stop(); }

C_DLLEXPORT int get_state() { return static_cast<int>(websocket.getReadyState()); }

C_DLLEXPORT int get_open_count() {
    std::lock_guard<std::mutex> lock(state_mutex);
    return open_count;
}

C_DLLEXPORT int get_error_count() {
    std::lock_guard<std::mutex> lock(state_mutex);
    return error_count;
}

C_DLLEXPORT int get_close_count() {
    std::lock_guard<std::mutex> lock(state_mutex);
    return close_count;
}

C_DLLEXPORT const char* get_last_error(int* length) {
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        last_error_out = last_error;
    }
    *length = static_cast<int>(last_error_out.length());
    return last_error_out.c_str();
}

C_DLLEXPORT bool has_pending_message() {
    std::lock_guard<std::mutex> lock(state_mutex);
    return !message_queue.empty();
}

C_DLLEXPORT const char* get_pending_message(int* length) {
    std::lock_guard<std::mutex> lock(state_mutex);
    if (message_queue.empty()) {
        *length = 0;
        return nullptr;
    }
    const std::string& message = message_queue.front();
    *length = static_cast<int>(message.length());
    return message.c_str();
}

C_DLLEXPORT void pop_pending_message() {
    std::lock_guard<std::mutex> lock(state_mutex);
    if (!message_queue.empty()) {
        message_queue.pop();
    }
}
