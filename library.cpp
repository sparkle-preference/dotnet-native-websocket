#include <macros.h>
#include <wide.h>
#include <atomic>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>

#include <ixwebsocket/IXHttpClient.h>
#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocket.h>
#include <psa/crypto.h>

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

// The PSA core is per process and its first init is not thread-safe: it happens here, before
// any socket exists, and every later psa_crypto_init from a socket thread returns early.
C_DLLEXPORT void initialize_network() {
    ix::initNetSystem();
    psa_crypto_init();
}

C_DLLEXPORT void finalize_network() { ix::uninitNetSystem(); }

C_DLLEXPORT void set_url(const char* url) { websocket.setUrl(url); }

C_DLLEXPORT void set_url_w(const char16_t* url) { websocket.setUrl(utf8(url)); }

// mbedtls does not use the OS certificate store; point this at a PEM CA
// bundle before start() so wss:// peers can be verified.
C_DLLEXPORT void set_ca_file(const char* path) {
    ix::SocketTLSOptions tls_options;
    tls_options.caFile = path;
    websocket.setTLSOptions(tls_options);
}

C_DLLEXPORT void set_ca_file_w(const char16_t* path) {
    ix::SocketTLSOptions tls_options;
    tls_options.caFile = ca_file_option(path);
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

C_DLLEXPORT void send_text_w(const char16_t* data) { websocket.sendText(utf8(data)); }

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

// kept apart from the websocket's state so neither clobbers the other's errors
std::mutex http_mutex;
std::string last_http_error;
std::string last_http_error_out;

static int fail_http(const std::string& message, const int code) {
    std::lock_guard<std::mutex> lock(http_mutex);
    last_http_error = message;
    return code;
}

// ca is a SocketTLSOptions::caFile value, or empty for ixwebsocket's default.
static int download(const std::string& url, const std::string& ca,
                    const std::filesystem::path& out_path, const std::string& out_name) {
    ix::HttpClient client;
    if (!ca.empty()) {
        // mbedtls does not read the OS certificate store, same as the socket
        ix::SocketTLSOptions tls_options;
        tls_options.caFile = ca;
        client.setTLSOptions(tls_options);
    }

    ix::HttpRequestArgsPtr args = client.createRequest();
    args->connectTimeout = 15;
    args->transferTimeout = 300;
    args->followRedirects = true;
    args->maxRedirects = 5;

    const ix::HttpResponsePtr response = client.get(url, args);
    if (response->errorCode != ix::HttpErrorCode::Ok) {
        return fail_http(response->errorMsg, -static_cast<int>(response->errorCode) - 1);
    }

    if (response->statusCode < 200 || response->statusCode >= 300) {
        return fail_http("http status " + std::to_string(response->statusCode), response->statusCode);
    }

    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return fail_http("could not open " + out_name, -1000);
    }

    out.write(response->body.data(), static_cast<std::streamsize>(response->body.size()));
    out.close();
    if (!out) {
        return fail_http("could not write " + out_name, -1001);
    }

    return response->statusCode;
}

// Blocking GET straight to a file, so a multi-megabyte body never crosses the
// interop boundary. Returns the HTTP status, or negative if it never got there.
C_DLLEXPORT int http_download(const char* url, const char* ca_path, const char* out_path) {
    if (url == nullptr || out_path == nullptr) {
        return fail_http("null url or output path", -1);
    }

    return download(url, ca_path == nullptr ? "" : ca_path, out_path, out_path);
}

C_DLLEXPORT int http_download_w(const char16_t* url, const char16_t* ca_path, const char16_t* out_path) {
    if (url == nullptr || out_path == nullptr) {
        return fail_http("null url or output path", -1);
    }

    const std::string ca = ca_path == nullptr || *ca_path == 0 ? "" : ca_file_option(ca_path);
    return download(utf8(url), ca, wide_path(out_path), utf8(out_path));
}

C_DLLEXPORT const char* get_last_http_error(int* length) {
    {
        std::lock_guard<std::mutex> lock(http_mutex);
        last_http_error_out = last_http_error;
    }
    *length = static_cast<int>(last_http_error_out.length());
    return last_http_error_out.c_str();
}

// Asynchronous requests, for callers wanting a response body rather than a
// file. Each runs on its own thread behind a handle; the worker holds a shared
// reference, so releasing one still in flight is safe.
static const int HTTP_PENDING = -1;
static const int HTTP_NO_SUCH_HANDLE = -1000;

struct HttpCall {
    std::atomic<int> status;
    std::string body;
    std::string error;

    HttpCall() : status(HTTP_PENDING) {}
};

std::mutex http_calls_mutex;
std::map<int, std::shared_ptr<HttpCall> > http_calls;
int http_next_handle = 1;

static std::shared_ptr<HttpCall> find_call(const int handle) {
    std::lock_guard<std::mutex> lock(http_calls_mutex);
    const std::map<int, std::shared_ptr<HttpCall> >::iterator found = http_calls.find(handle);
    return found == http_calls.end() ? std::shared_ptr<HttpCall>() : found->second;
}

// ca is a SocketTLSOptions::caFile value, or empty for ixwebsocket's default.
static int begin(const std::string& verb, const std::string& target, const std::string& ca,
                 const std::string& payload, const std::string& type) {
    std::shared_ptr<HttpCall> call(new HttpCall());
    int handle;
    {
        std::lock_guard<std::mutex> lock(http_calls_mutex);
        handle = http_next_handle++;
        http_calls[handle] = call;
    }

    std::thread([call, verb, target, ca, payload, type]() {
        ix::HttpClient client;
        if (!ca.empty()) {
            ix::SocketTLSOptions tls_options;
            tls_options.caFile = ca;
            client.setTLSOptions(tls_options);
        }

        ix::HttpRequestArgsPtr args = client.createRequest();
        args->connectTimeout = 15;
        args->transferTimeout = 60;
        args->followRedirects = true;
        args->maxRedirects = 5;
        if (!type.empty()) {
            args->extraHeaders["Content-Type"] = type;
        }

        const ix::HttpResponsePtr response = verb == "POST"
            ? client.post(target, payload, args)
            : client.get(target, args);

        if (response->errorCode != ix::HttpErrorCode::Ok) {
            call->error = response->errorMsg;
            call->status.store(-static_cast<int>(response->errorCode) - 1);
            return;
        }

        call->body = response->body;
        call->error.clear();
        // written last: the reader treats a settled status as "body is ready"
        call->status.store(response->statusCode);
    }).detach();

    return handle;
}

// Returns a handle, or 0 if the request could not be started. Pass "POST" with
// a body and content type, or anything else for a GET.
C_DLLEXPORT int http_begin(const char* method, const char* url, const char* ca_path,
                           const char* body, const char* content_type) {
    if (url == nullptr) {
        return 0;
    }

    return begin(method == nullptr ? "GET" : method, url, ca_path == nullptr ? "" : ca_path,
                 body == nullptr ? "" : body, content_type == nullptr ? "" : content_type);
}

C_DLLEXPORT int http_begin_w(const char16_t* method, const char16_t* url, const char16_t* ca_path,
                             const char16_t* body, const char16_t* content_type) {
    if (url == nullptr) {
        return 0;
    }

    const std::string ca = ca_path == nullptr || *ca_path == 0 ? "" : ca_file_option(ca_path);
    return begin(method == nullptr ? "GET" : utf8(method), utf8(url), ca, utf8(body), utf8(content_type));
}

C_DLLEXPORT int http_status(const int handle) {
    const std::shared_ptr<HttpCall> call = find_call(handle);
    return call ? call->status.load() : HTTP_NO_SUCH_HANDLE;
}

// Valid until http_release; copy it out before then.
C_DLLEXPORT const char* http_response(const int handle, int* length) {
    const std::shared_ptr<HttpCall> call = find_call(handle);
    if (!call) {
        *length = 0;
        return nullptr;
    }

    *length = static_cast<int>(call->body.length());
    return call->body.c_str();
}

C_DLLEXPORT const char* http_response_error(const int handle, int* length) {
    const std::shared_ptr<HttpCall> call = find_call(handle);
    if (!call) {
        *length = 0;
        return nullptr;
    }

    *length = static_cast<int>(call->error.length());
    return call->error.c_str();
}

C_DLLEXPORT void http_release(const int handle) {
    std::lock_guard<std::mutex> lock(http_calls_mutex);
    http_calls.erase(handle);
}
