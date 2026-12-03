#include "stoatpp/rest.h"
#include "stoatpp/exceptions.h"
#include "stoatpp/utils/logger.h"
#include <httplib.h>
#include <chrono>
#include <thread>
#include <algorithm>
#include <mutex>
#include <vector>
#include <iostream>
#include <sstream>
#include <iomanip>

namespace stoatpp {

static std::string url_encode(const std::string& value) {
    std::ostringstream escaped;
    escaped << std::hex;
    for (char c : value) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '~') {
            escaped << c;
        } else {
            escaped << '%' << std::uppercase << std::setw(2) << std::setfill('0') << (static_cast<int>(c) & 0xFF);
        }
    }
    return escaped.str();
}

rest_client::rest_client(const std::string& token, const ClientConfig& config)
    : token_(token), config_(config) {}

std::string rest_client::Response::error_message() const {
    if (body.is_object()) {
        if (body.contains("type") && body["type"].is_string()) {
            std::string msg = body["type"].get<std::string>();
            if (body.contains("permission") && body["permission"].is_string()) {
                msg += " (missing permission: " + body["permission"].get<std::string>() + ")";
            }
            return msg;
        }
        if (body.contains("error") && body["error"].is_string()) {
            return body["error"].get<std::string>();
        }
    }
    return "HTTP error " + std::to_string(status_code);
}

static rest_client::Response perform_request(
    const std::string& method,
    const std::string& path,
    nlohmann::json body,
    const std::string& token,
    const ClientConfig& config,
    utils::ratelimiter& ratelimiter,
    std::function<void(const std::string&, const std::string&, nlohmann::json&)> pre_hook,
    std::function<void(const std::string&, const std::string&, int, const std::string&)> error_cb = nullptr
) {
    if (path.find("00000000000000000000000000") != std::string::npos ||
        path.find("<#") != std::string::npos ||
        path.find("<@") != std::string::npos ||
        path.find("https:") != std::string::npos ||
        path.find("http:") != std::string::npos) {
        utils::logger::log(LogLevel::WARNING, "REST: rejected request to invalid path '" + path + "'", config);
        return rest_client::Response{404, nlohmann::json{{"type", "NotFound"}, {"error", "Invalid ID in request path"}}};
    }

    if (pre_hook) {
        pre_hook(method, path, body);
    }

    const std::string route_key = utils::ratelimiter::normalize_route(method, path);

    struct HttpClientPool {
        std::mutex mtx;
        std::vector<std::unique_ptr<httplib::Client>> idle;
        std::string base_url;
        int timeout_ms = 0;

        std::unique_ptr<httplib::Client> acquire(const ClientConfig& cfg) {
            std::lock_guard<std::mutex> lock(mtx);
            if (base_url != cfg.api_base_url || timeout_ms != cfg.http_timeout_ms) {
                idle.clear();
                base_url = cfg.api_base_url;
                timeout_ms = cfg.http_timeout_ms;
            }
            if (!idle.empty()) {
                auto cli = std::move(idle.back());
                idle.pop_back();
                return cli;
            }
            auto cli = std::make_unique<httplib::Client>(cfg.api_base_url);
            cli->set_connection_timeout(std::chrono::milliseconds(cfg.http_timeout_ms));
            cli->set_read_timeout(std::chrono::milliseconds(cfg.http_timeout_ms));
            cli->set_keep_alive(true);
            cli->set_tcp_nodelay(true);
            return cli;
        }

        void release(std::unique_ptr<httplib::Client> cli, const ClientConfig& cfg) {
            if (!cli) return;
            std::lock_guard<std::mutex> lock(mtx);
            if (base_url == cfg.api_base_url && timeout_ms == cfg.http_timeout_ms && idle.size() < 16) {
                idle.push_back(std::move(cli));
            }
        }
    };
    static HttpClientPool http_pool;

    struct PooledHttpClient {
        HttpClientPool& pool;
        const ClientConfig& cfg;
        std::unique_ptr<httplib::Client> cli;

        PooledHttpClient(HttpClientPool& p, const ClientConfig& c)
            : pool(p), cfg(c), cli(p.acquire(c)) {}
        ~PooledHttpClient() {
            if (cli) pool.release(std::move(cli), cfg);
        }
        httplib::Client& get() {
            if (!cli) cli = pool.acquire(cfg);
            return *cli;
        }
        void reset() { cli.reset(); }
    };

    int retries = 0;
    int rl_retries = 0;
    constexpr int max_rl_retries = 5;
    while (true) {
        if (config.http_respect_ratelimits) {
            while (true) {
                int wait_time = ratelimiter.acquire(route_key);
                if (wait_time <= 0) break;
                utils::logger::log(LogLevel::DEBUG, "Rate limit active for " + route_key + ". Sleeping for " + std::to_string(wait_time) + "ms", config);
                std::this_thread::sleep_for(std::chrono::milliseconds(wait_time));
            }
        }

        PooledHttpClient pooled(http_pool, config);
        httplib::Client& cli = pooled.get();

        httplib::Headers headers;
        if (config.token_type == TokenType::BOT) {
            headers.emplace("X-Bot-Token", token);
        } else {
            headers.emplace("X-Session-Token", token);
        }

        for (const auto& [k, v] : config.extra_headers) {
            headers.emplace(k, v);
        }

        httplib::Result res;
        std::string req_body_str = body.is_null() ? "" : body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        
        utils::logger::log(LogLevel::DEBUG, "REST: sending " + method + " " + path, config);

        if (method == "GET") {
            res = cli.Get(path, headers);
        } else if (method == "POST") {
            res = cli.Post(path, headers, req_body_str, "application/json");
        } else if (method == "PATCH") {
            res = cli.Patch(path, headers, req_body_str, "application/json");
        } else if (method == "PUT") {
            res = cli.Put(path, headers, req_body_str, "application/json");
        } else if (method == "DELETE") {
            if (req_body_str.empty()) {
                res = cli.Delete(path, headers);
            } else {
                res = cli.Delete(path, headers, req_body_str, "application/json");
            }
        } else {
            throw StoatException("Unsupported HTTP method: " + method);
        }

        if (!res) {
            auto err = res.error();
            pooled.reset();
            std::string err_msg = "Connection failed on " + method + " " + path + ": " + httplib::to_string(err);
            utils::logger::log(LogLevel::ERROR, err_msg, config);
            
            if (retries < config.http_retry_count) {
                retries++;
                utils::logger::log(LogLevel::INFO, "Retrying REST request (" + std::to_string(retries) + "/" + std::to_string(config.http_retry_count) + ")", config);
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }
            if (error_cb) {
                error_cb(method, path, 0, err_msg);
            }
            return rest_client::Response{0, nlohmann::json{{"error", err_msg}}};
        }

        int status = res->status;
        nlohmann::json resp_body;
        try {
            if (!res->body.empty()) {
                resp_body = nlohmann::json::parse(res->body);
            }
        } catch (...) {
            resp_body = nlohmann::json{{"raw_body", res->body}};
        }

        std::string bucket_id = res->get_header_value("X-RateLimit-Bucket");

        std::string limit_val = res->get_header_value("X-RateLimit-Limit");
        std::string remaining_val = res->get_header_value("X-RateLimit-Remaining");
        std::string reset_val = res->get_header_value("X-RateLimit-Reset-After");

        if (!limit_val.empty() && !remaining_val.empty() && !reset_val.empty()) {
            try {
                int limit = std::stoi(limit_val);
                int remaining = std::stoi(remaining_val);
                int reset_after = std::stoi(reset_val);

                const std::string& effective_bucket = bucket_id.empty() ? route_key : bucket_id;
                utils::logger::log(LogLevel::TRACE, "RateLimit Headers for Bucket " + effective_bucket + ": Limit=" + limit_val + " Remaining=" + remaining_val + " Reset=" + reset_val + "ms", config);
                ratelimiter.update(effective_bucket, limit, remaining, reset_after, route_key);
            } catch (...) {}
        }

        if (status == 429) {
            int retry_after = config.ratelimit_retry_delay_ms;
            if (resp_body.is_object() && resp_body.contains("retry_after") && resp_body["retry_after"].is_number()) {
                retry_after = resp_body["retry_after"].get<int>();
            } else if (!reset_val.empty()) {
                try { retry_after = std::stoi(reset_val); } catch (...) {}
            }
            retry_after = std::max(50, retry_after) + 25;

            ratelimiter.mark_limited(route_key, bucket_id, retry_after);
            utils::logger::log(LogLevel::WARNING, "Rate limited (429) on " + route_key + ". Retrying in " + std::to_string(retry_after) + "ms", config);

            if (config.http_respect_ratelimits && rl_retries < max_rl_retries) {
                ++rl_retries;
                std::this_thread::sleep_for(std::chrono::milliseconds(retry_after));
                continue;
            } else {
                if (error_cb) {
                    error_cb(method, path, status, "Rate limit hit");
                }
                throw RateLimitError("Rate limit hit on " + path, retry_after);
            }
        }

        if (status < 200 || status >= 300) {
            std::string err_msg;
            if (resp_body.is_object()) {
                if (resp_body.contains("type") && resp_body["type"].is_string()) {
                    err_msg = resp_body["type"].get<std::string>();
                    if (resp_body.contains("permission") && resp_body["permission"].is_string()) {
                        err_msg += " (missing permission: " + resp_body["permission"].get<std::string>() + ")";
                    }
                } else if (resp_body.contains("error") && resp_body["error"].is_string()) {
                    err_msg = resp_body["error"].get<std::string>();
                } else {
                    err_msg = resp_body.dump();
                }
            } else {
                err_msg = "HTTP error " + std::to_string(status);
            }
            if (error_cb) {
                error_cb(method, path, status, err_msg);
            }
        }

        return rest_client::Response{status, resp_body};
    }
}

rest_client::Response rest_client::get(const std::string& path) {
    return perform_request("GET", path, nullptr, token_, config_, ratelimiter_, pre_request_hook_, error_callback_);
}

rest_client::Response rest_client::post(const std::string& path, const nlohmann::json& body) {
    return perform_request("POST", path, body, token_, config_, ratelimiter_, pre_request_hook_, error_callback_);
}

rest_client::Response rest_client::patch(const std::string& path, const nlohmann::json& body) {
    return perform_request("PATCH", path, body, token_, config_, ratelimiter_, pre_request_hook_, error_callback_);
}

rest_client::Response rest_client::put(const std::string& path, const nlohmann::json& body) {
    return perform_request("PUT", path, body, token_, config_, ratelimiter_, pre_request_hook_, error_callback_);
}

rest_client::Response rest_client::del(const std::string& path, const nlohmann::json& body) {
    return perform_request("DELETE", path, body, token_, config_, ratelimiter_, pre_request_hook_, error_callback_);
}

rest_client::Response rest_client::upload_file(const std::string& path,
                                               const std::string& filename,
                                               const std::vector<uint8_t>& data,
                                               const std::string& mime_type) {
    httplib::Client cli(config_.autumn_url);
    cli.set_connection_timeout(std::chrono::milliseconds(config_.http_timeout_ms));
    cli.set_read_timeout(std::chrono::milliseconds(config_.http_timeout_ms));
    cli.set_follow_location(true);

    httplib::Headers headers;
    if (config_.token_type == TokenType::BOT) {
        headers.emplace("X-Bot-Token", token_);
    } else {
        headers.emplace("X-Session-Token", token_);
    }
    for (const auto& [k, v] : config_.extra_headers) {
        headers.emplace(k, v);
    }

    std::string file_content(data.begin(), data.end());
    httplib::MultipartFormDataItems items = {
        { "file", file_content, filename, mime_type }
    };

    int retries = 0;
    while (true) {
        utils::logger::log(LogLevel::DEBUG, "REST: uploading file to Autumn " + path, config_);
        auto res = cli.Post(path, headers, items);
        if (!res) {
            std::string err_msg = "File upload to Autumn failed: " + httplib::to_string(res.error());
            if (retries < config_.http_retry_count) {
                retries++;
                utils::logger::log(LogLevel::INFO, "Retrying Autumn upload (" + std::to_string(retries) + "/" + std::to_string(config_.http_retry_count) + ")", config_);
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }
            return rest_client::Response{0, nlohmann::json{{"error", err_msg}}};
        }

        int status = res->status;
        nlohmann::json resp_body;
        try {
            if (!res->body.empty()) {
                resp_body = nlohmann::json::parse(res->body);
            }
        } catch (...) {
            resp_body = nlohmann::json{{"raw_body", res->body}};
        }

        if (status == 429) {
            int retry_after = config_.ratelimit_retry_delay_ms;
            std::string ra_header = res->get_header_value("Retry-After");
            if (resp_body.is_object() && resp_body.contains("retry_after") && resp_body["retry_after"].is_number()) {
                retry_after = resp_body["retry_after"].get<int>();
            } else if (!ra_header.empty()) {
                try { retry_after = std::stoi(ra_header) * 1000; } catch (...) {}
            }

            utils::logger::log(LogLevel::WARNING, "Autumn upload rate limited (429). Retrying in " + std::to_string(retry_after) + "ms", config_);

            if (retries < config_.http_retry_count) {
                retries++;
                std::this_thread::sleep_for(std::chrono::milliseconds(retry_after));
                continue;
            }
        }

        return Response{status, resp_body};
    }
}

std::string rest_client::upload_from_url(const std::string& image_url,
                                         const std::string& filename,
                                         const std::string& mime_type) {
    if (image_url.empty()) return "";

    // Bypass the local upload cache as Revolt/Stoat server requires unique file IDs per message/embed.
    // The server already de-duplicates file contents based on SHA-256 hash internally.

    // Strip scheme to get host + path for httplib
    std::string url = image_url;
    std::string scheme;
    if (url.rfind("https://", 0) == 0) { scheme = "https://"; url = url.substr(8); }
    else if (url.rfind("http://", 0) == 0) { scheme = "http://"; url = url.substr(7); }

    auto slash = url.find('/');
    std::string host = (slash == std::string::npos) ? url : url.substr(0, slash);
    std::string path = (slash == std::string::npos) ? "/" : url.substr(slash);

    utils::logger::log(LogLevel::DEBUG, "upload_from_url: fetching " + scheme + host + path, config_);

    httplib::Client fetch_cli(scheme + host);
    fetch_cli.set_connection_timeout(std::chrono::milliseconds(config_.http_timeout_ms));
    fetch_cli.set_read_timeout(std::chrono::milliseconds(config_.http_timeout_ms));
    fetch_cli.set_follow_location(true);

    httplib::Headers fetch_headers = {
        {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"},
        {"Accept", "image/webp,image/png,image/jpeg,image/gif,image/*;q=0.8,*/*;q=0.5"}
    };

    auto fetch_res = fetch_cli.Get(path, fetch_headers);
    if (!fetch_res || fetch_res->status < 200 || fetch_res->status >= 300) {
        utils::logger::log(LogLevel::ERROR, "upload_from_url: failed to fetch image from " + image_url, config_);
        return "";
    }

    if (fetch_res->body.empty()) {
        utils::logger::log(LogLevel::ERROR, "upload_from_url: fetched empty image data from " + image_url, config_);
        return "";
    }

    std::vector<uint8_t> data(fetch_res->body.begin(), fetch_res->body.end());

    // Determine effective MIME type and matching file extension
    std::string effective_mime = mime_type;
    std::string ct_header = fetch_res->get_header_value("Content-Type");
    if (!ct_header.empty()) {
        auto semi = ct_header.find(';');
        if (semi != std::string::npos) {
            ct_header = ct_header.substr(0, semi);
        }
        ct_header.erase(0, ct_header.find_first_not_of(" \t"));
        ct_header.erase(ct_header.find_last_not_of(" \t") + 1);
        if (!ct_header.empty()) {
            effective_mime = ct_header;
        }
    }

    // Magic bytes detection fallback
    if (data.size() >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
        effective_mime = "image/jpeg";
    } else if (data.size() >= 4 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
        effective_mime = "image/png";
    } else if (data.size() >= 4 && data[0] == 'G' && data[1] == 'I' && data[2] == 'F' && data[3] == '8') {
        effective_mime = "image/gif";
    } else if (data.size() >= 12 && data[0] == 'R' && data[1] == 'I' && data[2] == 'F' && data[3] == 'F' &&
               data[8] == 'W' && data[9] == 'E' && data[10] == 'B' && data[11] == 'P') {
        effective_mime = "image/webp";
    }

    std::string effective_filename = filename;
    std::string target_ext;
    if (effective_mime == "image/jpeg" || effective_mime == "image/jpg") target_ext = ".jpg";
    else if (effective_mime == "image/png") target_ext = ".png";
    else if (effective_mime == "image/gif") target_ext = ".gif";
    else if (effective_mime == "image/webp") target_ext = ".webp";
    else if (effective_mime == "image/svg+xml") target_ext = ".svg";

    if (!target_ext.empty()) {
        size_t dot_pos = effective_filename.rfind('.');
        if (dot_pos != std::string::npos) {
            effective_filename = effective_filename.substr(0, dot_pos) + target_ext;
        } else {
            effective_filename += target_ext;
        }
    }

    auto up_res = upload_file("/attachments", effective_filename, data, effective_mime);
    if (!up_res.success()) {
        utils::logger::log(LogLevel::ERROR, "upload_from_url: Autumn upload failed for " + effective_filename + " (" + effective_mime + "): " + up_res.error_message(), config_);
        return "";
    }

    if (up_res.body.contains("id") && up_res.body["id"].is_string()) {
        std::string file_id = up_res.body["id"].get<std::string>();
        // Do not cache the file ID to ensure subsequent requests get a fresh ID.
        return file_id;
    }
    utils::logger::log(LogLevel::ERROR, "upload_from_url: no id in Autumn response: " + up_res.body.dump(), config_);
    return "";
}

int rest_client::remaining_calls(const std::string& bucket) const {
    return ratelimiter_.remaining(bucket);
}

int rest_client::reset_after_ms(const std::string& bucket) const {
    return ratelimiter_.check(bucket);
}

void rest_client::set_pre_request_hook(std::function<void(const std::string& method,
                                                           const std::string& path,
                                                           nlohmann::json& body)> hook) {
    pre_request_hook_ = hook;
}

// 1. System & Utility Endpoints
rest_client::Response rest_client::get_node_info() {
    return get("/");
}

rest_client::Response rest_client::get_stats() {
    return get("/stats");
}

rest_client::Response rest_client::get_gateway() {
    return get("/gateway");
}

rest_client::Response rest_client::create_report(const models::ReportPayload& payload) {
    return post("/safety/report", payload.to_json());
}

rest_client::Response rest_client::create_webhook(const std::string& channel_id, const std::string& name, const std::optional<std::string>& avatar_id) {
    nlohmann::json body;
    body["name"] = name;
    if (avatar_id) body["avatar"] = *avatar_id;
    return post("/channels/" + channel_id + "/webhooks", body);
}

rest_client::Response rest_client::get_channel_webhooks(const std::string& channel_id) {
    return get("/channels/" + channel_id + "/webhooks");
}

rest_client::Response rest_client::delete_webhook(const std::string& webhook_id) {
    return del("/webhooks/" + webhook_id);
}

rest_client::Response rest_client::execute_webhook(const std::string& webhook_id, const std::string& webhook_token, const models::WebhookExecutePayload& payload) {
    return post("/webhooks/" + webhook_id + "/" + webhook_token, payload.to_json());
}

rest_client::Response rest_client::get_attachment_metadata(const std::string& attachment_id) {
    return get("/attachments/" + attachment_id);
}

rest_client::Response rest_client::get_user_settings() {
    return get("/sync/settings");
}

rest_client::Response rest_client::update_user_settings(const nlohmann::json& delta) {
    return post("/sync/settings", delta);
}

rest_client::Response rest_client::get_unread_channels() {
    return get("/sync/unreads");
}

// 2. Messages, Reactions & Pins
rest_client::Response rest_client::get_messages(const std::string& channel_id, const models::MessageQuery& query) {
    return get("/channels/" + channel_id + "/messages" + query.to_query_string());
}

rest_client::Response rest_client::get_message(const std::string& channel_id, const std::string& message_id) {
    return get("/channels/" + channel_id + "/messages/" + message_id);
}

rest_client::Response rest_client::search_messages(const std::string& channel_id, const models::MessageSearchQuery& query) {
    return post("/channels/" + channel_id + "/search", query.to_json());
}

rest_client::Response rest_client::delete_messages_bulk(const std::string& channel_id, const std::vector<std::string>& message_ids) {
    nlohmann::json body;
    body["ids"] = message_ids;
    return del("/channels/" + channel_id + "/messages/bulk", body);
}

rest_client::Response rest_client::remove_reaction(const std::string& channel_id, const std::string& message_id, const std::string& emoji, const std::optional<std::string>& user_id) {
    std::string path = "/channels/" + channel_id + "/messages/" + message_id + "/reactions/" + url_encode(emoji);
    if (user_id) path += "?user_id=" + *user_id;
    return del(path);
}

rest_client::Response rest_client::get_pinned_messages(const std::string& channel_id) {
    return get("/channels/" + channel_id + "/pins");
}

rest_client::Response rest_client::pin_message(const std::string& channel_id, const std::string& message_id) {
    return post("/channels/" + channel_id + "/messages/" + message_id + "/pin");
}

rest_client::Response rest_client::unpin_message(const std::string& channel_id, const std::string& message_id) {
    return del("/channels/" + channel_id + "/messages/" + message_id + "/pin");
}

// 3. Servers, Members & Roles
rest_client::Response rest_client::create_server(const std::string& name, const std::optional<std::string>& description) {
    nlohmann::json body;
    body["name"] = name;
    if (description) body["description"] = *description;
    return post("/servers", body);
}

rest_client::Response rest_client::edit_server(const std::string& server_id, const nlohmann::json& fields) {
    return patch("/servers/" + server_id, fields);
}

rest_client::Response rest_client::move_channel_to_category(const std::string& server_id, const std::string& channel_id, const std::string& category_id_or_name) {
    auto srv_res = get_server(server_id);
    if (!srv_res.success()) return srv_res;

    nlohmann::json categories = nlohmann::json::array();
    if (srv_res.body.contains("categories") && srv_res.body["categories"].is_array()) {
        categories = srv_res.body["categories"];
    }

    // 1. Remove the channel_id from all existing categories
    for (auto& cat : categories) {
        if (cat.contains("channels") && cat["channels"].is_array()) {
            auto& chs = cat["channels"];
            for (auto it = chs.begin(); it != chs.end(); ) {
                if (it->is_string() && it->get<std::string>() == channel_id) {
                    it = chs.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }

    // 2. Find target category. We match by ID, or case-insensitive title.
    bool found = false;
    std::string target = category_id_or_name;
    std::transform(target.begin(), target.end(), target.begin(), ::tolower);

    for (auto& cat : categories) {
        bool matches = false;
        if (cat.contains("id") && cat["id"].is_string() && cat["id"].get<std::string>() == category_id_or_name) {
            matches = true;
        } else if (cat.contains("title") && cat["title"].is_string()) {
            std::string title = cat["title"].get<std::string>();
            std::transform(title.begin(), title.end(), title.begin(), ::tolower);
            if (title == target) {
                matches = true;
            }
        }

        if (matches) {
            if (!cat.contains("channels") || !cat["channels"].is_array()) {
                cat["channels"] = nlohmann::json::array();
            }
            cat["channels"].push_back(channel_id);
            found = true;
            break;
        }
    }

    // 3. If not found, create a new category (or place in default if that's what was requested)
    if (!found) {
        if (target == "default" || target.empty()) {
            // Find or create default
            bool found_default = false;
            for (auto& cat : categories) {
                if (cat.contains("id") && cat["id"].is_string() && cat["id"].get<std::string>() == "default") {
                    cat["channels"].push_back(channel_id);
                    found_default = true;
                    break;
                }
            }
            if (!found_default) {
                nlohmann::json def_cat = nlohmann::json::object();
                def_cat["id"] = "default";
                def_cat["title"] = "Default";
                def_cat["channels"] = {channel_id};
                categories.push_back(def_cat);
            }
        } else {
            // Generate a random ID
            std::string cat_id = "";
            const std::string alphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
            for (int i = 0; i < 26; ++i) cat_id += alphabet[rand() % alphabet.length()];

            nlohmann::json new_cat = nlohmann::json::object();
            new_cat["id"] = cat_id;
            new_cat["title"] = category_id_or_name;
            new_cat["channels"] = {channel_id};
            categories.push_back(new_cat);
        }
    }

    nlohmann::json fields;
    fields["categories"] = categories;
    return edit_server(server_id, fields);
}

rest_client::Response rest_client::leave_server(const std::string& server_id) {
    return del("/servers/" + server_id);
}

rest_client::Response rest_client::get_server_invites(const std::string& server_id) {
    return get("/servers/" + server_id + "/invites");
}

rest_client::Response rest_client::get_server_bans(const std::string& server_id) {
    return get("/servers/" + server_id + "/bans");
}

rest_client::Response rest_client::ban_user(const std::string& server_id, const std::string& user_id, const std::optional<std::string>& reason) {
    nlohmann::json body = nlohmann::json::object();
    if (reason) body["reason"] = *reason;
    return put("/servers/" + server_id + "/bans/" + user_id, body);
}

rest_client::Response rest_client::unban_user(const std::string& server_id, const std::string& user_id) {
    return del("/servers/" + server_id + "/bans/" + user_id);
}

rest_client::Response rest_client::get_server_members(const std::string& server_id) {
    return get("/servers/" + server_id + "/members");
}

rest_client::Response rest_client::edit_member(const std::string& server_id, const std::string& user_id, const nlohmann::json& fields) {
    return patch("/servers/" + server_id + "/members/" + user_id, fields);
}

rest_client::Response rest_client::kick_member(const std::string& server_id, const std::string& user_id) {
    return del("/servers/" + server_id + "/members/" + user_id);
}

rest_client::Response rest_client::create_role(const std::string& server_id, const std::string& name) {
    nlohmann::json body;
    body["name"] = name;
    return post("/servers/" + server_id + "/roles", body);
}

rest_client::Response rest_client::edit_role(const std::string& server_id, const std::string& role_id, const nlohmann::json& fields) {
    return patch("/servers/" + server_id + "/roles/" + role_id, fields);
}

rest_client::Response rest_client::delete_role(const std::string& server_id, const std::string& role_id) {
    return del("/servers/" + server_id + "/roles/" + role_id);
}

// 4. Channels & Permissions
rest_client::Response rest_client::get_server_channels(const std::string& server_id) {
    // Revolt/Stoat does not expose GET /servers/:id/channels; channels are
    // returned via GET /servers/:id?include_channels=true.
    auto res = get("/servers/" + server_id + "?include_channels=true");
    if (res.success() && res.body.is_object() &&
        res.body.contains("channels") && res.body["channels"].is_array()) {
        return Response{res.status_code, res.body["channels"]};
    }
    return res;
}

rest_client::Response rest_client::create_channel(const std::string& server_id, const std::string& channel_type, const std::string& name) {
    nlohmann::json body;
    body["channel_type"] = channel_type;
    body["name"] = name;
    return post("/servers/" + server_id + "/channels", body);
}

rest_client::Response rest_client::edit_channel(const std::string& channel_id, const nlohmann::json& fields) {
    return patch("/channels/" + channel_id, fields);
}

rest_client::Response rest_client::delete_channel(const std::string& channel_id) {
    return del("/channels/" + channel_id);
}

rest_client::Response rest_client::get_channel_invites(const std::string& channel_id) {
    return get("/channels/" + channel_id + "/invites");
}

rest_client::Response rest_client::create_channel_invite(const std::string& channel_id) {
    return post("/channels/" + channel_id + "/invites");
}

rest_client::Response rest_client::get_channel_permissions(const std::string& channel_id) {
    return get("/channels/" + channel_id + "/permissions");
}

rest_client::Response rest_client::set_channel_permission(const std::string& channel_id, const std::string& role_id, int64_t allow_mask, int64_t deny_mask) {
    nlohmann::json body;
    body["permissions"] = {{"allow", allow_mask}, {"deny", deny_mask}};
    return put("/channels/" + channel_id + "/permissions/" + role_id, body);
}

rest_client::Response rest_client::delete_channel_permission(const std::string& channel_id, const std::string& role_id) {
    return del("/channels/" + channel_id + "/permissions/" + role_id);
}

rest_client::Response rest_client::add_group_recipient(const std::string& channel_id, const std::string& user_id) {
    return put("/channels/" + channel_id + "/recipients/" + user_id);
}

rest_client::Response rest_client::remove_group_recipient(const std::string& channel_id, const std::string& user_id) {
    return del("/channels/" + channel_id + "/recipients/" + user_id);
}

// 5. Users & Relationships
rest_client::Response rest_client::get_user_profile(const std::string& user_id) {
    return get("/users/" + user_id + "/profile");
}

rest_client::Response rest_client::get_mutual_friends_and_servers(const std::string& user_id) {
    return get("/users/" + user_id + "/mutual");
}

rest_client::Response rest_client::edit_current_user(const nlohmann::json& fields) {
    return patch("/users/@me", fields);
}

rest_client::Response rest_client::get_relationships() {
    return get("/users/relationships");
}

rest_client::Response rest_client::set_relationship(const std::string& user_id, const std::string& relationship_status) {
    nlohmann::json body;
    body["status"] = relationship_status;
    return put("/users/" + user_id + "/relationship", body);
}

rest_client::Response rest_client::delete_relationship(const std::string& user_id) {
    return del("/users/" + user_id + "/relationship");
}

// 6. Custom Emojis
rest_client::Response rest_client::create_custom_emoji(const std::string& name, const std::string& file_id, const std::optional<std::string>& server_id) {
    nlohmann::json body;
    body["name"] = name;
    if (server_id) {
        body["parent"] = {
            {"type", "Server"},
            {"id", *server_id}
        };
    }
    return put("/custom/emoji/" + file_id, body);
}

rest_client::Response rest_client::get_custom_emoji(const std::string& emoji_id) {
    return get("/custom/emoji/" + emoji_id);
}

rest_client::Response rest_client::delete_custom_emoji(const std::string& emoji_id) {
    return del("/custom/emoji/" + emoji_id);
}

// 7. Authentication & Session Management
rest_client::Response rest_client::login_session(const std::string& email, const std::string& password, const std::string& friendly_name) {
    nlohmann::json body;
    body["email"] = email;
    body["password"] = password;
    body["friendly_name"] = friendly_name;
    return post("/auth/session/login", body);
}

rest_client::Response rest_client::logout_session() {
    return post("/auth/session/logout");
}

rest_client::Response rest_client::get_all_sessions() {
    return get("/auth/session/all");
}

rest_client::Response rest_client::delete_session(const std::string& session_id) {
    return del("/auth/session/" + session_id);
}

rest_client::Response rest_client::create_account(const std::string& email, const std::string& password) {
    nlohmann::json body;
    body["email"] = email;
    body["password"] = password;
    return post("/auth/account/create", body);
}

rest_client::Response rest_client::verify_account(const std::string& verification_token) {
    nlohmann::json body;
    body["token"] = verification_token;
    return post("/auth/account/verify", body);
}

rest_client::Response rest_client::reset_password(const std::string& email) {
    nlohmann::json body;
    body["email"] = email;
    return post("/auth/account/password/reset", body);
}

rest_client::Response rest_client::delete_account() {
    return post("/auth/account/delete");
}

rest_client::Response rest_client::verify_totp(const std::string& mfa_token, const std::string& challenge_code) {
    nlohmann::json body;
    body["token"] = mfa_token;
    body["code"] = challenge_code;
    return post("/auth/mfa/totp", body);
}

rest_client::Response rest_client::use_mfa_ticket(const std::string& ticket_id, const std::string& mfa_token) {
    nlohmann::json body;
    body["ticket"] = ticket_id;
    body["token"] = mfa_token;
    return post("/auth/mfa/ticket", body);
}

// 8. Direct Messaging & Voice Calls
rest_client::Response rest_client::get_active_dms() {
    return get("/users/dms");
}

rest_client::Response rest_client::open_dm(const std::string& user_id) {
    return get("/users/" + user_id + "/dm");
}

rest_client::Response rest_client::get_voice_call_info(const std::string& channel_id) {
    return get("/channels/" + channel_id + "/call");
}

// 9. Custom Bot Management
rest_client::Response rest_client::create_bot(const std::string& name) {
    nlohmann::json body;
    body["name"] = name;
    return post("/bots", body);
}

rest_client::Response rest_client::get_bot(const std::string& bot_id) {
    return get("/bots/" + bot_id);
}

rest_client::Response rest_client::edit_bot(const std::string& bot_id, const nlohmann::json& fields) {
    return patch("/bots/" + bot_id, fields);
}

rest_client::Response rest_client::delete_bot(const std::string& bot_id) {
    return del("/bots/" + bot_id);
}

rest_client::Response rest_client::invite_bot(const std::string& bot_id, const std::string& server_id, const std::string& channel_id) {
    nlohmann::json body;
    body["server"] = server_id;
    body["channel"] = channel_id;
    return post("/bots/" + bot_id + "/invite", body);
}

// 1. System & Utility (additional Webhooks)
rest_client::Response rest_client::get_webhook(const std::string& webhook_id) {
    return get("/webhooks/" + webhook_id);
}

rest_client::Response rest_client::edit_webhook(const std::string& webhook_id, const nlohmann::json& fields) {
    return patch("/webhooks/" + webhook_id, fields);
}

// 2. Messages, Reactions & Pins (additional)
rest_client::Response rest_client::clear_reactions(const std::string& channel_id, const std::string& message_id) {
    return del("/channels/" + channel_id + "/messages/" + message_id + "/reactions");
}

rest_client::Response rest_client::acknowledge_message(const std::string& channel_id, const std::string& message_id) {
    return put("/channels/" + channel_id + "/ack/" + message_id);
}

rest_client::Response rest_client::acknowledge_channel(const std::string& channel_id) {
    return put("/channels/" + channel_id + "/ack");
}

// 3. Servers, Members & Roles (additional)
rest_client::Response rest_client::get_server(const std::string& server_id) {
    return get("/servers/" + server_id);
}

rest_client::Response rest_client::get_server_member(const std::string& server_id, const std::string& user_id) {
    return get("/servers/" + server_id + "/members/" + user_id);
}

rest_client::Response rest_client::get_server_emojis(const std::string& server_id) {
    return get("/servers/" + server_id + "/emojis");
}

// 4. Channels & Permissions (additional)
rest_client::Response rest_client::get_channel(const std::string& channel_id) {
    return get("/channels/" + channel_id);
}

// 5. Users & Relationships (additional)
rest_client::Response rest_client::get_user(const std::string& user_id) {
    return get("/users/" + user_id);
}

rest_client::Response rest_client::get_user_default_avatar(const std::string& user_id) {
    return get("/users/" + user_id + "/default_avatar");
}

// 7. Authentication & Session Management (additional)
rest_client::Response rest_client::reset_password_apply(const std::string& token, const std::string& new_password) {
    nlohmann::json body;
    body["token"] = token;
    body["password"] = new_password;
    return patch("/auth/account/reset_password", body);
}

rest_client::Response rest_client::change_password(const std::string& current_password, const std::string& new_password) {
    nlohmann::json body;
    body["current_password"] = current_password;
    body["new_password"] = new_password;
    return patch("/auth/account/change/password", body);
}

rest_client::Response rest_client::change_email(const std::string& current_password, const std::string& new_email) {
    nlohmann::json body;
    body["current_password"] = current_password;
    body["new_email"] = new_email;
    return patch("/auth/account/change/email", body);
}

rest_client::Response rest_client::delete_all_sessions(bool revoke_self) {
    nlohmann::json body;
    body["revoke_self"] = revoke_self;
    std::string path = "/auth/session/all?revoke_self=" + std::string(revoke_self ? "true" : "false");
    return del(path, body);
}

rest_client::Response rest_client::get_mfa_methods() {
    return get("/auth/mfa/methods");
}

rest_client::Response rest_client::get_mfa_recovery_codes() {
    return get("/auth/mfa/recovery");
}

rest_client::Response rest_client::regenerate_mfa_recovery_codes() {
    return post("/auth/mfa/recovery");
}

// 10. Invites & Onboarding
rest_client::Response rest_client::get_invite(const std::string& invite_code) {
    return get("/invites/" + invite_code);
}

rest_client::Response rest_client::accept_invite(const std::string& invite_code) {
    return post("/invites/" + invite_code);
}

rest_client::Response rest_client::get_onboarding_status() {
    return get("/onboard/hello");
}

rest_client::Response rest_client::complete_onboarding(const std::string& username) {
    nlohmann::json body;
    body["username"] = username;
    return post("/onboard/complete", body);
}

rest_client::Response rest_client::execute_webhook_with_token(const std::string& webhook_id, const std::string& token, const models::WebhookExecutePayload& payload) {
    return post("/webhooks/" + webhook_id + "/" + token, payload.to_json());
}

rest_client::Response rest_client::get_webhook_with_token(const std::string& webhook_id, const std::string& token) {
    return get("/webhooks/" + webhook_id + "/" + token);
}

rest_client::Response rest_client::edit_webhook_with_token(const std::string& webhook_id, const std::string& token, const nlohmann::json& fields) {
    return patch("/webhooks/" + webhook_id + "/" + token, fields);
}

rest_client::Response rest_client::delete_webhook_with_token(const std::string& webhook_id, const std::string& token) {
    return del("/webhooks/" + webhook_id + "/" + token);
}

rest_client::Response rest_client::edit_webhook_message(const std::string& webhook_id, const std::string& token, const std::string& message_id, const nlohmann::json& fields) {
    return patch("/webhooks/" + webhook_id + "/" + token + "/" + message_id, fields);
}

rest_client::Response rest_client::delete_webhook_message(const std::string& webhook_id, const std::string& token, const std::string& message_id) {
    return del("/webhooks/" + webhook_id + "/" + token + "/" + message_id);
}

rest_client::Response rest_client::execute_github_webhook(const std::string& webhook_id, const std::string& token, const nlohmann::json& payload) {
    return post("/webhooks/" + webhook_id + "/" + token + "/github", payload);
}

rest_client::Response rest_client::add_reaction(const std::string& channel_id, const std::string& message_id, const std::string& emoji) {
    return put("/channels/" + channel_id + "/messages/" + message_id + "/reactions/" + url_encode(emoji));
}

rest_client::Response rest_client::set_channel_default_permission(const std::string& channel_id, int64_t deny_mask) {
    nlohmann::json body;
    body["permissions"] = {{"allow", 0}, {"deny", deny_mask}};
    return put("/channels/" + channel_id + "/permissions/default", body);
}

rest_client::Response rest_client::get_user_flags(const std::string& user_id) {
    return get("/users/" + user_id + "/flags");
}

rest_client::Response rest_client::change_username(const std::string& username, const std::optional<std::string>& password) {
    nlohmann::json body;
    body["username"] = username;
    if (password) body["password"] = *password;
    return patch("/users/@me/username", body);
}

rest_client::Response rest_client::create_group(const std::string& name, const std::vector<std::string>& users) {
    nlohmann::json body;
    body["name"] = name;
    body["users"] = users;
    return post("/channels/create", body);
}

rest_client::Response rest_client::get_group_members(const std::string& channel_id) {
    return get("/channels/" + channel_id + "/members");
}

rest_client::Response rest_client::join_voice_call(const std::string& channel_id,
                                                    const std::string& node) {
    return post("/channels/" + channel_id + "/join_call",
                nlohmann::json{{"node", node}});
}

rest_client::Response rest_client::end_voice_ring(const std::string& channel_id, const std::string& user_id) {
    return put("/channels/" + channel_id + "/end_ring/" + user_id);
}

rest_client::Response rest_client::get_owned_bots() {
    return get("/bots/@me");
}

rest_client::Response rest_client::get_bot_invite_info(const std::string& bot_id) {
    return get("/bots/" + bot_id + "/invite");
}

rest_client::Response rest_client::create_message(const std::string& channel_id, const models::MessagePayload& payload) {
    return post("/channels/" + channel_id + "/messages", payload.to_json());
}

rest_client::Response rest_client::create_message(const std::string& channel_id, const nlohmann::json& payload_json) {
    return post("/channels/" + channel_id + "/messages", payload_json);
}

rest_client::Response rest_client::edit_message(const std::string& channel_id, const std::string& message_id, const nlohmann::json& fields) {
    return patch("/channels/" + channel_id + "/messages/" + message_id, fields);
}

rest_client::Response rest_client::delete_message(const std::string& channel_id, const std::string& message_id) {
    return del("/channels/" + channel_id + "/messages/" + message_id);
}

rest_client::Response rest_client::edit_role_ranks(const std::string& server_id, const std::vector<std::string>& rank_order) {
    nlohmann::json body = {{"ranks", rank_order}};
    return patch("/servers/" + server_id + "/roles/ranks", body);
}

rest_client::Response rest_client::search_users(const std::string& query) {
    return get("/users/search?query=" + url_encode(query));
}

} // namespace stoatpp
