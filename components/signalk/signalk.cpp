

#include "esphome/core/preferences.h"
#include "esphome/core/application.h"
#include "esphome/core/log.h"
#include <algorithm>
#include <chrono>
#include <iterator>
#include <regex>
#ifdef USE_ESP32
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#else
#include <thread>
#endif
// #include "esphome/components/wifi/wifi_component.h"

#include "signalk.h"
#include "utils.h"
#ifdef USE_NETWORK
#include "esphome/components/network/util.h"
#endif

namespace esphome {
namespace signalk {

static const char *const TAG = "signalk";

// Bounds of the transport inbox; oldest messages are dropped beyond these.
static const size_t INBOX_MAX_MESSAGES = 64;
static const size_t INBOX_MAX_BYTES = 128 * 1024;
// Subscription changes are batched for this long before being sent.
static const uint32_t SUBSCRIPTION_DEBOUNCE_MS = 200;
// A discovered server that disconnected is looked up again for this long before the last known address is used.
static const uint32_t REDISCOVERY_TIMEOUT_MS = 10000;
// While nothing is found the search is repeated every second; it is only logged this often.
static const uint32_t DISCOVERY_LOG_EVERY_POLLS = 30;
// Servers that refused the token, skipped until the server is forgotten or the device restarts.
static const size_t MAX_REJECTED_SERVERS = 4;
// Wait this long before asking the server for metadata again after a failed request.
static const uint32_t METADATA_RETRY_MS = 10000;
// Access requests are sent at most this often, and much less often while the server refuses them (each
// refusal is kept by the server for an hour).
static const uint32_t ACCESS_REQUEST_INTERVAL_MS = 2000;
static const uint32_t ACCESS_REQUEST_REFUSED_RETRY_MS = 30000;
// A pending request is polled every second; this many replies in a row that aren't understood drop it.
static const uint32_t ACCESS_POLL_UNREADABLE_MAX = 30;
// The HTTP worker ends after this long without a request, so a connected device doesn't keep its stack.
static const uint32_t HTTP_WORKER_IDLE_MS = 30000;
#ifdef USE_ESP32
// esp_http_client with a TLS handshake (as the ESPHelm runtime's own HTTPS worker).
static const uint32_t HTTP_WORKER_STACK = 8192;
#endif

/// Logs only the first characters of a secret.
static std::string redact(const std::string &secret) {
  return secret.empty() ? std::string("<none>") : secret.substr(0, 4) + "...";
}

void SignalK::subscribe(SignalkSubscriber *sensor) {
  sensors_.push_back(sensor);
  SubscriptionRow row;
  row.path = sensor->get_path();
  row.period = sensor->get_period();
  row.format = sensor->get_format();
  row.policy = sensor->get_policy();
  row.min_period = sensor->get_min_period();
  subscriptions_.add(row);
}

uint32_t SignalK::add_listener(const std::string &path, SignalKListener callback) {
  uint32_t id = next_listener_id_++;
  listeners_.push_back(Listener{id, path, std::move(callback)});
  SubscriptionRow row;
  row.path = path;
  subscriptions_.add(row);
  subscriptions_changed_at_ = sk_millis();
  return id;
}

void SignalK::remove_listener(uint32_t id) {
  for (auto it = listeners_.begin(); it != listeners_.end(); ++it) {
    if (it->id == id) {
      subscriptions_.remove(it->path);
      listeners_.erase(it);
      subscriptions_changed_at_ = sk_millis();
      return;
    }
  }
}

SignalKAccessState SignalK::access_state() const {
  if (prefered_access_method_ == SignalKPreferedAccessMethod::LOGIN) {
    if (login_state_ == SignalKLoginState::DENIED)
      return SignalKAccessState::DENIED;
    return token_.empty() ? SignalKAccessState::NO_TOKEN : SignalKAccessState::AUTHORIZED;
  }
  switch (request_access_state_) {
    case SignalKRequestAccessState::PENDING:
      return SignalKAccessState::PENDING_APPROVAL;
    case SignalKRequestAccessState::DENIED:
      return SignalKAccessState::DENIED;
    case SignalKRequestAccessState::COMPLETED:
      return token_.empty() ? SignalKAccessState::NO_TOKEN : SignalKAccessState::AUTHORIZED;
    default:
      return SignalKAccessState::NO_TOKEN;
  }
}

// -------- Transport hand-off (any thread) --------

void SignalK::signal_connected() {
  stream_connected_ = true;
  connected_event_ = true;
}

void SignalK::signal_disconnected() {
  stream_connected_ = false;
  disconnected_event_ = true;
}

void SignalK::enqueue_message(std::string &&msg) {
  std::lock_guard<std::mutex> lock(inbox_mutex_);
  inbox_bytes_ += msg.size();
  inbox_.push_back(std::move(msg));
  while (!inbox_.empty() && (inbox_.size() > INBOX_MAX_MESSAGES || inbox_bytes_ > INBOX_MAX_BYTES)) {
    inbox_bytes_ -= inbox_.front().size();
    inbox_.pop_front();
    inbox_dropped_++;
  }
}

// -------- Main loop --------

void SignalK::loop() {
  Fingerprint fp;
  if (tls_trust().take_learned(fp)) {
    ESP_LOGI(TAG, "Pinned the certificate of SignalK server %s:%u, SHA-256 %s", host_.c_str(), port_,
             format_fingerprint(fp).c_str());
    if (!trying_server_)  // a server being tried is saved, with its pin, once it accepts the token
      save_tls();
  }
  if (tls_trust().take_refused(fp))
    this->certificate_refused(fp);
  this->poll_http();
  if (disconnected_event_.exchange(false)) {
    this->on_disconnected();
  }
  if (connected_event_.exchange(false)) {
    this->on_connected();
  }

  std::deque<std::string> batch;
  uint32_t dropped;
  {
    std::lock_guard<std::mutex> lock(inbox_mutex_);
    batch.swap(inbox_);
    inbox_bytes_ = 0;
    dropped = inbox_dropped_;
    inbox_dropped_ = 0;
  }
  messages_dropped_ += dropped;
  if (dropped > 0) {
    ESP_LOGW(TAG, "Dropped %u queued messages (inbox full)", (unsigned) dropped);
  }
  for (auto &msg : batch) {
    this->on_message(msg);
  }
  // Publish new values of YAML-declared sensors right away (they only flag changes).
  for (auto *sensor : sensors_) {
    sensor->update();
  }

  if (stream_connected_ && subscriptions_.pending() != SubscriptionSet::Action::NONE &&
      sk_millis() - subscriptions_changed_at_ >= SUBSCRIPTION_DEBOUNCE_MS) {
    this->sync_subscriptions();
  }
  if (stream_connected_ && sk_millis() >= metadata_next_attempt_at_) {
    this->sync_metadata();
  }
}

static std::string subscribe_message(const std::vector<SubscriptionRow> &rows) {
  JsonDocument doc;
  doc["context"] = "vessels.self";
  JsonArray subscribe = doc["subscribe"].to<JsonArray>();
  for (const auto &r : rows) {
    JsonObject subscription = subscribe.add<JsonObject>();
    subscription["path"] = r.path;
    subscription["period"] = r.period;
    subscription["format"] = r.format;
    subscription["policy"] = r.policy;
    subscription["minPeriod"] = r.min_period;
  }
  std::string output;
  serializeJson(doc, output);
  return output;
}

void SignalK::sync_subscriptions() {
  switch (subscriptions_.pending()) {
    case SubscriptionSet::Action::NONE:
      return;
    case SubscriptionSet::Action::SUBSCRIBE_ADDED: {
      auto rows = subscriptions_.added();
      ESP_LOGD(TAG, "Subscribing to %u more paths", (unsigned) rows.size());
      if (!send(subscribe_message(rows)))
        return;
      break;
    }
    case SubscriptionSet::Action::RESUBSCRIBE_ALL: {
      // signalk-server only supports unsubscribing from everything; a per-path unsubscribe
      // closes the socket. So drop all and subscribe the full set again.
      auto rows = subscriptions_.all();
      ESP_LOGD(TAG, "Resubscribing to %u paths", (unsigned) rows.size());
      if (!send(R"({"context":"*","unsubscribe":[{"path":"*"}]})"))
        return;
      if (!rows.empty() && !send(subscribe_message(rows)))
        return;
      break;
    }
  }
  subscriptions_.mark_synced();
}

void SignalK::setup() {
  ESP_LOGD(TAG, "Setup");

  host_configured_ = !host_.empty();
  bool saved_tls = false, saved_pinned = false;
  Fingerprint saved_pin{};
  const bool have_tls = load_tls(saved_tls, saved_pinned, saved_pin);
  if (host_configured_) {
    tls_ = tls_mode_ == SignalKTlsMode::ON;
    // A pin saved for this host over TLS; a record from before TLS was turned on pins anew.
    tls_trust().set(tls_ && have_tls && saved_tls && saved_pinned, saved_pin);
  }
  ServerCandidate saved;
  if (!host_configured_ && load_server(saved)) {
    // Bound to a server: only it is accepted when it is looked up, the token (or the login) must not go to
    // another server that happens to be on the network. Found again like after a disconnect, with the
    // saved address as the fallback.
    saved.tls = have_tls && saved_tls;
    tls_ = saved.tls;
    tls_trust().set(tls_ && saved_pinned, saved_pin);
    host_ = saved.connect_host();
    port_ = saved.port;
    discovered_server_ = saved;
    host_discovered_ = true;
    rediscovering_ = true;
    rediscovery_started_at_ = sk_millis();
    ESP_LOGI(TAG, "Bound to SignalK server %s:%u%s", host_.c_str(), port_, tls_ ? " (TLS)" : "");
  }

  if (!this->user_name_.empty() && !this->user_password_.empty()) {
    prefered_access_method_ = SignalKPreferedAccessMethod::LOGIN;
    ESP_LOGD(TAG, "Using LOGIN as prefered access method");
    return;
  }

  load_token();
  ESP_LOGD(TAG, "Using REQUEST_ACCESS as prefered access method");
  prefered_access_method_ = SignalKPreferedAccessMethod::REQUEST_ACCESS;

  if (!token_.empty()) {
    request_access_state_ = SignalKRequestAccessState::HASTOKEN;
  } else if (load_access_href()) {
    // Restarted while waiting for approval: ask that request again (a new one would be refused).
    request_access_state_ = SignalKRequestAccessState::PENDING;
    ESP_LOGI(TAG, "Waiting for the access request %s", request_access_href_.c_str());
  }
}

bool SignalK::resolve_server() {
  if (!host_.empty() && !rediscovering_)
    return true;
  if (rediscovering_ && sk_millis() - rediscovery_started_at_ >= REDISCOVERY_TIMEOUT_MS) {
    ESP_LOGW(TAG, "SignalK server not found again, using the last known address %s:%u", host_.c_str(), port_);
    rediscovering_ = false;
    return true;
  }

  std::vector<ServerCandidate> found;
  if (poll_discovery(found) == DiscoveryPoll::PENDING)
    return false;
  servers_found_.clear();
  std::copy_if(found.begin(), found.end(), std::back_inserter(servers_found_), usable_server);
  scan_requested_ = false;

  if (rediscovering_) {
    // Only come back to the server we had: credentials and the access token must not go to a different
    // server that just happens to be on the network.
    ServerCandidate bound;
    ServerMatch match = ServerMatch::NONE;
    if (!pick_bound_server(found, discovered_server_, rejected_servers_, bound, match)) {
      if (discovery_polls_without_result_++ % DISCOVERY_LOG_EVERY_POLLS == 0)
        ESP_LOGW(TAG, "SignalK server %s:%u not found with mDNS, still looking", host_.c_str(), port_);
      return false;
    }
    if (match == ServerMatch::VESSEL) {
      try_server(bound);
    } else {
      if (bound.connect_host() != host_ || bound.port != port_)
        ESP_LOGI(TAG, "SignalK server found again at %s:%u", bound.connect_host().c_str(), bound.port);
      bind_server(bound);
    }
    return true;
  }
  const ServerCandidate *server = pick_server(found);
  if (server == nullptr) {
    if (discovery_polls_without_result_++ % DISCOVERY_LOG_EVERY_POLLS == 0)
      ESP_LOGW(TAG, "No SignalK server found with mDNS, still looking (set 'host' to skip the search)");
    return false;
  }
  if (found.size() > 1) {
    ESP_LOGW(TAG, "Found %u SignalK servers with mDNS, using %s:%u (set 'host' to choose another)",
             (unsigned) found.size(), server->connect_host().c_str(), server->port);
  } else {
    ESP_LOGI(TAG, "Found SignalK server %s:%u with mDNS", server->connect_host().c_str(), server->port);
  }
  bind_server(*server);
  return true;
}

void SignalK::bind_server(const ServerCandidate &server) {
  // Saved when it changes (a first server, another address), not on every reconnect.
  SavedServer now{}, before{};  // a server too long to keep stays an empty record
  to_saved_server(server, now);
  to_saved_server(discovered_server_, before);
  // Another server than the bound one (not the same one at a new address) has a certificate of its own.
  const bool other_server = !host_discovered_ || server.tls != discovered_server_.tls ||
                            match_server(server, discovered_server_) < ServerMatch::HOST_NAME;
  const bool changed = other_server || !same_saved_server(now, before);
  if (other_server) {
    tls_trust().clear();
    tls_refused_ = false;
  }
  tls_ = server.tls;
  host_ = server.connect_host();
  port_ = server.port;
  discovered_server_ = server;
  host_discovered_ = true;
  rediscovering_ = false;
  discovery_polls_without_result_ = 0;
  trying_server_ = false;
  if (changed)
    save_server();
}

void SignalK::try_server(const ServerCandidate &server) {
  // Kept to come back to; while trying, nothing is saved, so a restart is bound to it again.
  if (!trying_server_) {
    bound_server_ = discovered_server_;
    bound_pinned_ = tls_trust().pinned();
    bound_pin_ = tls_trust().pin();
  }
  // A server that turned SSL on is found with another port: its certificate is pinned while it is tried, and
  // saved once it accepts the token. Both over TLS: the pin stays, the same certificate is the same server.
  if (!server.tls || !bound_server_.tls)
    tls_trust().clear();
  tls_ = server.tls;
  ESP_LOGW(TAG,
           "SignalK server %s:%u has this vessel's id but not the address or host name of %s:%u; trying it, "
           "the token is kept if it refuses it",
           server.connect_host().c_str(), server.port, bound_server_.connect_host().c_str(), bound_server_.port);
  host_ = server.connect_host();
  port_ = server.port;
  discovered_server_ = server;
  host_discovered_ = true;
  rediscovering_ = false;
  discovery_polls_without_result_ = 0;
  trying_server_ = true;
}

void SignalK::confirm_server() {
  if (!trying_server_)
    return;
  trying_server_ = false;
  ESP_LOGI(TAG, "Bound to SignalK server %s:%u%s", host_.c_str(), port_, tls_ ? " (TLS)" : "");
  save_server();
}

void SignalK::refuse_tried_server() {
  ESP_LOGW(TAG,
           "SignalK server %s:%u refused the token, so it is not the server the token came from; looking for "
           "%s:%u again",
           host_.c_str(), port_, bound_server_.connect_host().c_str(), bound_server_.port);
  if (rejected_servers_.size() < MAX_REJECTED_SERVERS)
    rejected_servers_.push_back(discovered_server_);
  back_to_bound_server();
  rediscovering_ = true;
  rediscovery_started_at_ = sk_millis();
}

void SignalK::back_to_bound_server() {
  if (!trying_server_)
    return;
  discovered_server_ = bound_server_;
  host_ = bound_server_.connect_host();
  port_ = bound_server_.port;
  tls_ = bound_server_.tls;
  tls_trust().set(bound_pinned_, bound_pin_);
  tls_refused_ = false;
  trying_server_ = false;
}

void SignalK::poll_scan() {
  if (!scan_requested_)
    return;
  if (host_configured_) {
    scan_requested_ = false;
    return;
  }
  std::vector<ServerCandidate> found;
  if (poll_discovery(found) == DiscoveryPoll::PENDING)
    return;
  servers_found_.clear();
  std::copy_if(found.begin(), found.end(), std::back_inserter(servers_found_), usable_server);
  scan_requested_ = false;
}

void SignalK::choose_server(const ServerCandidate &server) {
  if (host_configured_ || !usable_server(server))
    return;
  // Chosen by hand: the same vessel id alone is another server (a second server on board), not this one.
  const ServerCandidate &bound = trying_server_ ? bound_server_ : discovered_server_;
  if (host_discovered_ && match_server(server, bound) >= ServerMatch::HOST_NAME) {
    // The same server, the token stays. Reconnect when it is somewhere else now.
    const bool moved = server.connect_host() != host_ || server.port != port_;
    bind_server(server);
    if (moved)
      disconnect();
    return;
  }
  ESP_LOGI(TAG, "Switching to SignalK server %s:%u", server.connect_host().c_str(), server.port);
  forget_server();
  bind_server(server);
}

void SignalK::forget_server() {
  if (host_configured_) {
    if (!tls_)
      return;
    ESP_LOGI(TAG, "Forgetting the SignalK server's certificate; the next connection pins it again");
    disconnect();
    tls_trust().clear();
    tls_refused_ = false;
    save_tls();
    return;
  }
  ESP_LOGI(TAG, "Forgetting the SignalK server and its token");
  disconnect();
  tls_trust().clear();
  tls_refused_ = false;
  tls_ = false;
  trying_server_ = false;
  rejected_servers_.clear();
  token_.clear();
  save_token();
  discovered_server_ = ServerCandidate();
  host_.clear();
  host_discovered_ = false;
  rediscovering_ = false;
  save_server();
  request_access_href_.clear();
  save_access_href();
  request_access_state_ = SignalKRequestAccessState::UNKNOWN;
  login_state_ = SignalKLoginState::UNKNOWN;
}

void SignalK::server_unreachable() {
  back_to_bound_server();  // look for the bound server, not the one being tried
  if (host_discovered_ && !rediscovering_) {
    ESP_LOGW(TAG, "SignalK server %s:%u not reachable, looking for it again", host_.c_str(), port_);
    rediscovering_ = true;
    rediscovery_started_at_ = sk_millis();
  }
}

void SignalK::update() {
#ifdef USE_NETWORK
  // Nothing can be reached before the network is up; a request then would count the server as gone and
  // start a search on every boot.
  if (!network::is_connected()) {
    network_was_up_ = false;
    return;
  }
  if (!network_was_up_) {
    network_was_up_ = true;
    if (rediscovering_)
      rediscovery_started_at_ = sk_millis();  // the search starts now
  }
#endif
  if (!this->resolve_server())
    return;
  this->poll_scan();
  // The server presented another certificate: the token must not go to it. The user forgets the server (or
  // chooses another) to pin again.
  if (tls_refused_)
    return;
  if (http_busy())
    return;  // its reply comes first
  if (prefered_access_method_ == SignalKPreferedAccessMethod::REQUEST_ACCESS) {
    if (this->request_access_state_ == SignalKRequestAccessState::HASTOKEN)
      this->validate_token();
    else if (this->request_access_state_ == SignalKRequestAccessState::UNKNOWN)
      this->send_access_request();
    else if (this->request_access_state_ == SignalKRequestAccessState::PENDING)
      this->poll_access_request();
    else if (this->request_access_state_ == SignalKRequestAccessState::COMPLETED && !is_connected())
      this->connect("/signalk/v1/stream?subscribe=none");
  } else {
    if (prefered_access_method_ == SignalKPreferedAccessMethod::LOGIN && login_state_ == SignalKLoginState::UNKNOWN)
      this->login();
    else if (this->login_state_ == SignalKLoginState::COMPLETED && !is_connected())
      this->connect("/signalk/v1/stream?subscribe=none");
  }
}

void SignalK::dump_config() {}

void SignalK::on_connected() {
  // A fresh connection has no subscriptions: send the full set now (no debounce).
  ESP_LOGI(TAG, "Connected to SignalK stream");
  confirm_server();
  subscriptions_.mark_disconnected();
  metadata_next_attempt_at_ = 0;
  this->sync_subscriptions();
  // Copy: a callback may add callbacks.
  auto callbacks = connect_callbacks_;
  for (auto &callback : callbacks)
    callback();
}

void SignalK::on_disconnected() {
  ESP_LOGW(TAG, "Disconnected from SignalK server");
  // Replies can't reach the server any more, and it answers 504 itself.
  pending_puts_.clear();
  // The server may have a new address. The transport reports every failed reconnect as a disconnect, so
  // the window only starts with the first one.
  back_to_bound_server();
  if (host_discovered_ && !rediscovering_) {
    rediscovering_ = true;
    rediscovery_started_at_ = sk_millis();
  }
  login_state_ = SignalKLoginState::UNKNOWN;
  if (!token_.empty())
    request_access_state_ = SignalKRequestAccessState::HASTOKEN;
  else
    request_access_state_ = SignalKRequestAccessState::UNKNOWN;
  for (auto it = sensors_.begin(); it != sensors_.end(); ++it) {
    // it->second->disconnected();
    (*it)->disconnected();
  }
  for (auto *source : meta_sources_) {
    source->disconnected();
  }
}

void SignalK::login() {
  if (login_state_ == SignalKLoginState::COMPLETED) {
    return;
  }
  // Throttle login requests to once every 2 seconds
  static uint32_t last_login_attempt = 0;
  uint32_t now = sk_millis();
  if (now - last_login_attempt < 2000) {
    return;
  }
  last_login_attempt = now;

  JsonDocument doc;
  doc["username"] = this->user_name_;
  doc["password"] = this->user_password_;
  std::string msg;
  serializeJson(doc, msg);
  ESP_LOGD(TAG, "Trying to login as %s", this->user_name_.c_str());
  this->start_http(HttpJob::LOGIN, true, "/signalk/v1/auth/login", std::move(msg));
}

void SignalK::on_login_reply(const HttpResponse &response) {
  ESP_LOGD(TAG, "Login request response: HTTP %d", response.status_code);  // body holds the token
  if (response.status_code <= 0) {
    server_unreachable();
    return;
  }

  JsonDocument resp_doc;
  DeserializationError error = deserializeJson(resp_doc, response.body);
  if (error) {
    ESP_LOGE(TAG, "Failed to parse access request response: %s", error.c_str());
    return;
  }

  token_ = resp_doc["token"] | "";
  if (!token_.empty()) {
    save_token();
    login_state_ = SignalKLoginState::COMPLETED;
    ESP_LOGI(TAG, "Login request successful");
  } else if (resp_doc["result"] == 401) {
    login_state_ = SignalKLoginState::DENIED;
    ESP_LOGE(TAG, "Login request denied");
  }
}

void SignalK::send_access_request() {
  if (!token_.empty()) {
    request_access_state_ = SignalKRequestAccessState::HASTOKEN;
    return;
  }
  // At most one request every 2 seconds, longer after a refusal (see below).
  uint32_t now = sk_millis();
  if (static_cast<int32_t>(now - next_access_request_at_) < 0) {
    return;
  }
  next_access_request_at_ = now + ACCESS_REQUEST_INTERVAL_MS;
  JsonDocument doc;
  doc["clientId"] = get_uuid();
  doc["description"] = "ESPHome device: " + App.get_name();
  // Displays PUT (switches, autopilot) and publish deltas, so ask for read/write up front.
  doc["permissions"] = "readwrite";
  std::string msg;
  serializeJson(doc, msg);

  ESP_LOGD(TAG, "Trying to request access: %s", msg.c_str());
  this->start_http(HttpJob::ACCESS_REQUEST, true, "/signalk/v1/access/requests", std::move(msg));
}

void SignalK::on_access_request_reply(const HttpResponse &response) {
  ESP_LOGD(TAG, "Access request response: %s", response.body.c_str());
  if (response.status_code <= 0) {
    server_unreachable();
    return;
  }

  const AccessReplyInfo reply = parse_access_reply(response.status_code, response.body);
  switch (reply.reply) {
    case AccessReply::PENDING:
      request_access_state_ = SignalKRequestAccessState::PENDING;
      request_access_href_ = reply.href;
      access_poll_unreadable_ = 0;
      save_access_href();  // a restart while waiting asks this request again, not a new one
      ESP_LOGW(TAG, "Access request is pending approval");
      break;
    case AccessReply::APPROVED:
    case AccessReply::DENIED:
      access_request_decided(reply);
      break;
    case AccessReply::REFUSED:
      // Usually an earlier request of this device is still pending (from before a restart). Its link is
      // unknown, so the refusal's own link never gets a token: try again later, a new request is taken once
      // the earlier one is approved, denied or forgotten by the server.
      next_access_request_at_ = sk_millis() + ACCESS_REQUEST_REFUSED_RETRY_MS;
      ESP_LOGW(TAG, "Access request refused: %s. Approve or deny the earlier request in the SignalK admin UI",
               reply.message.empty() ? "no reason given" : reply.message.c_str());
      break;
    case AccessReply::GONE:
    case AccessReply::UNREADABLE:
      ESP_LOGE(TAG, "Unexpected access request response: HTTP %d", response.status_code);
      break;
  }
}

void SignalK::access_request_decided(const AccessReplyInfo &reply) {
  request_access_href_.clear();
  save_access_href();
  if (reply.reply == AccessReply::DENIED) {
    request_access_state_ = SignalKRequestAccessState::DENIED;
    ESP_LOGE(TAG, "Access request denied");
    return;
  }
  request_access_state_ = SignalKRequestAccessState::COMPLETED;
  token_ = reply.token;
  save_token();
  ESP_LOGI(TAG, "Access request approved, token %s", redact(token_).c_str());
  confirm_server();  // its token comes from this server
}

void SignalK::poll_access_request() {
  // Throttle down polling to once per second
  static uint32_t last_request_access_attempt = 0;
  uint32_t now = sk_millis();
  if (now - last_request_access_attempt < 1000) {
    return;
  }
  last_request_access_attempt = now;

  this->start_http(HttpJob::ACCESS_POLL, false, request_access_href_);
}

void SignalK::on_access_poll_reply(const HttpResponse &response) {
  ESP_LOGD(TAG, "Access request status response: HTTP %d", response.status_code);  // body may hold the token
  if (response.status_code <= 0) {
    server_unreachable();
    return;
  }

  if (request_access_state_ != SignalKRequestAccessState::PENDING)
    return;  // decided meanwhile
  AccessReplyInfo reply = parse_access_reply(response.status_code, response.body);
  // A link that only ever gives replies we don't understand is as good as gone.
  if (reply.reply != AccessReply::UNREADABLE)
    access_poll_unreadable_ = 0;
  else if (++access_poll_unreadable_ >= ACCESS_POLL_UNREADABLE_MAX)
    reply.reply = AccessReply::GONE;
  switch (reply.reply) {
    case AccessReply::PENDING:
      break;
    case AccessReply::APPROVED:
    case AccessReply::DENIED:
      access_request_decided(reply);
      break;
    case AccessReply::REFUSED:
    case AccessReply::GONE:
      // A link that never gets a token (an older firmware polled refusals), or one the server forgot: ask anew.
      ESP_LOGW(TAG, "Access request %s, sending a new one",
               reply.reply == AccessReply::GONE ? "is no longer known to the server" : "was refused");
      access_poll_unreadable_ = 0;
      request_access_href_.clear();
      save_access_href();
      request_access_state_ = SignalKRequestAccessState::UNKNOWN;
      break;
    case AccessReply::UNREADABLE:
      ESP_LOGW(TAG, "Unexpected access request status response: HTTP %d", response.status_code);
      break;
  }
}

void SignalK::validate_token() {
  static uint32_t last_validation_attempt = 0;
  uint32_t now = sk_millis();
  if (now - last_validation_attempt < 2000) {
    return;
  }
  last_validation_attempt = now;
  ESP_LOGD(TAG, "Validating token");
  this->start_http(HttpJob::VALIDATE_TOKEN, false, "/signalk/v1/stream");
}

void SignalK::on_validate_reply(const HttpResponse &response) {
  ESP_LOGD(TAG, "Token validation response: HTTP %d", response.status_code);
  if (response.status_code == 426) {
    request_access_state_ = SignalKRequestAccessState::COMPLETED;
    ESP_LOGI(TAG, "Token validation successful");
    confirm_server();
  } else if (response.status_code == 401 && trying_server_) {
    refuse_tried_server();  // the token stays: it belongs to the server we were bound to
  } else if (response.status_code == 401) {
    token_.clear();
    save_token();
    request_access_state_ = SignalKRequestAccessState::UNKNOWN;
    ESP_LOGE(TAG, "Token validation failed: HTTP %d", response.status_code);
  } else if (response.status_code <= 0) {
    server_unreachable();
  } else {
    ESP_LOGW(TAG, "Unexpected response during token validation: HTTP %d", response.status_code);
  }
}

// The token's preference record, 0-terminated. ESPHome's host preferences keep at most 255 bytes per record;
// on the ESP32 it stays 256 bytes, as devices have saved it so far (another size would lose their token).
#ifdef USE_HOST
static constexpr size_t TOKEN_MAX_LENGTH = 255;
#else
static constexpr size_t TOKEN_MAX_LENGTH = 256;
#endif

void SignalK::save_token() {
  char token_buffer[TOKEN_MAX_LENGTH] = {0};
  auto pref = global_preferences->make_preference<char[TOKEN_MAX_LENGTH]>(10000, true);
  memcpy(token_buffer, token_.c_str(), std::min(token_.size(), sizeof(token_buffer) - 1));
  // Written now, like the access request: the request is gone once approved, so a token lost to a restart
  // would need a new approval.
  if (pref.save(&token_buffer) && global_preferences->sync()) {
    ESP_LOGI(TAG, "Saved token to preferences: %s", redact(token_).c_str());
  } else {
    ESP_LOGE(TAG, "Failed to save token");
  }
}

void SignalK::load_token() {
  char token_buffer[TOKEN_MAX_LENGTH] = {0};
  auto pref = global_preferences->make_preference<char[TOKEN_MAX_LENGTH]>(10000, true);
  if (pref.load(&token_buffer)) {
    token_ = std::string(token_buffer);
    if (!token_.empty()) {
      request_access_state_ = SignalKRequestAccessState::HASTOKEN;
      ESP_LOGI(TAG, "Loaded token: %s", redact(token_).c_str());
      return;
    }
  } else {
    ESP_LOGW(TAG, "No token stored in flash");
  }
}

// Next to the token (10000). A record with port 0 means no server is bound. 10001 held an earlier text
// record; it is no longer read.
static const uint32_t SERVER_PREF_KEY = 10003;

void SignalK::save_server() {
  SavedServer record{};
  if (host_discovered_ && !to_saved_server(discovered_server_, record))
    ESP_LOGW(TAG, "The SignalK server's name is too long to keep; it is looked up again after a restart");
  auto pref = global_preferences->make_preference<SavedServer>(SERVER_PREF_KEY, true);
  // Written now: it changes only when another server is chosen, and a restart must find it.
  if (!pref.save(&record) || !global_preferences->sync())
    ESP_LOGE(TAG, "Failed to save the SignalK server");
  save_tls();
}

bool SignalK::load_server(ServerCandidate &out) {
  SavedServer record{};
  auto pref = global_preferences->make_preference<SavedServer>(SERVER_PREF_KEY, true);
  return pref.load(&record) && from_saved_server(record, out);
}

// Next to the server (10003): TLS and the pinned certificate. Devices saved before TLS have no record.
static const uint32_t TLS_PREF_KEY = 10004;

void SignalK::save_tls() {
  SavedTls record = to_saved_tls(tls_, tls_trust().pinned(), tls_trust().pin());
  auto pref = global_preferences->make_preference<SavedTls>(TLS_PREF_KEY, true);
  // Written now: a pin lost to a restart is learned again from whatever answers then.
  if (!pref.save(&record) || !global_preferences->sync())
    ESP_LOGE(TAG, "Failed to save the SignalK server's certificate");
}

bool SignalK::load_tls(bool &tls, bool &pinned, Fingerprint &pin) {
  SavedTls record{};
  auto pref = global_preferences->make_preference<SavedTls>(TLS_PREF_KEY, true);
  return pref.load(&record) && from_saved_tls(record, tls, pinned, pin);
}

void SignalK::certificate_refused(const Fingerprint &got) {
  if (trying_server_) {
    // Only the vessel id matched, and it isn't the server whose certificate is pinned.
    ESP_LOGW(TAG, "SignalK server %s:%u presented another certificate than the pinned one (SHA-256 %s)", host_.c_str(),
             port_, format_fingerprint(got).c_str());
    refuse_tried_server();
    return;
  }
  if (!tls_refused_) {
    ESP_LOGE(TAG,
             "SignalK server %s:%u presented another certificate: SHA-256 %s, pinned %s. Nothing is sent to it; "
             "forget the server to trust the new certificate",
             host_.c_str(), port_, format_fingerprint(got).c_str(), format_fingerprint(tls_trust().pin()).c_str());
  }
  tls_refused_ = true;
  tls_refused_fp_ = got;
  disconnect();
}

std::string SignalK::base_url() const {
  char port[8];
  snprintf(port, sizeof(port), ":%u", static_cast<unsigned>(port_));
  return (tls_ ? "https://" : "http://") + host_ + port;
}

SignalKTlsState SignalK::tls_state() const {
  if (!tls_)
    return SignalKTlsState::PLAIN;
  if (tls_refused_)
    return SignalKTlsState::REFUSED;
  return tls_trust().pinned() ? SignalKTlsState::PINNED : SignalKTlsState::PINNING;
}

std::string SignalK::tls_fingerprint(size_t bytes) const {
  return tls_ && tls_trust().pinned() ? format_fingerprint(tls_trust().pin(), bytes) : std::string();
}

// The link of the access request waiting for approval, so a restart asks it again. Empty when none is.
static const uint32_t ACCESS_HREF_PREF_KEY = 10002;

void SignalK::save_access_href() {
  char buffer[ACCESS_REQUEST_HREF_MAX + 1] = {0};
  if (usable_access_href(request_access_href_))
    memcpy(buffer, request_access_href_.c_str(), request_access_href_.size());
  auto pref = global_preferences->make_preference<char[ACCESS_REQUEST_HREF_MAX + 1]>(ACCESS_HREF_PREF_KEY, true);
  // Written now rather than at the next flash write interval: a restart soon after must find it. It changes
  // once per request.
  if (!pref.save(&buffer) || !global_preferences->sync())
    ESP_LOGE(TAG, "Failed to save the access request");
}

bool SignalK::load_access_href() {
  char buffer[ACCESS_REQUEST_HREF_MAX + 1] = {0};
  auto pref = global_preferences->make_preference<char[ACCESS_REQUEST_HREF_MAX + 1]>(ACCESS_HREF_PREF_KEY, true);
  if (!pref.load(&buffer))
    return false;
  buffer[ACCESS_REQUEST_HREF_MAX] = '\0';
  const std::string href(buffer);
  if (!usable_access_href(href))
    return false;
  request_access_href_ = href;
  return true;
}

void SignalK::on_message(const std::string &msg) {
  ESP_LOGV(TAG, "Received message: %s", msg.c_str());
  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, msg);
  if (error) {
    ESP_LOGW(TAG, "Ignoring unparsable message (%u bytes): %s", (unsigned) msg.size(), error.c_str());
    return;
  }
  if (doc["updates"].is<JsonArray>()) {
    deltas_received_++;
    last_delta_ms_ = sk_millis();
  }
  // A delta may carry several updates (e.g. one per source); process all of them.
  for (JsonObject update : doc["updates"].as<JsonArray>()) {
    JsonArray arr = update["values"].as<JsonArray>();
    if (!arr.isNull())
      this->on_receive_delta(arr);
    signalk_meta_paths(update, [this](const char *path) {
      for (const auto &listener : meta_listeners_)
        listener(path);
    });
  }
  ForwardedPut put;
  if (parse_forwarded_put(doc.as<JsonVariantConst>(), put))
    this->handle_forwarded_put(put);
}

void SignalK::add_put_handler(const std::string &path, SignalKPutHandler handler) {
  if (put_handlers_.count(path))
    ESP_LOGW(TAG, "Two handlers for PUT %s, the last one is used", path.c_str());
  put_handlers_[path] = std::move(handler);
}

void SignalK::handle_forwarded_put(const ForwardedPut &put) {
  last_put_request_id_ = put.request_id;
  if (put.items.size() != 1) {
    ESP_LOGW(TAG, "PUT %s has %u paths, only one is supported", put.request_id.c_str(), (unsigned) put.items.size());
    send(put_reply_json(put.request_id, 400, "One path per PUT is supported"));
    return;
  }
  const PutItem &item = put.items[0];
  auto it = put_handlers_.find(item.path);
  if (it == put_handlers_.end()) {
    ESP_LOGW(TAG, "PUT for %s, which this device does not handle", item.path.c_str());
    send(put_reply_json(put.request_id, 405, "PUT not supported for " + item.path));
    return;
  }
  ESP_LOGD(TAG, "PUT %s (%s)", item.path.c_str(), put.request_id.c_str());
  pending_puts_.add(put.request_id, sk_millis());
  SignalKPutHandler handler = it->second;  // the handler may add or replace handlers
  std::optional<PutReply> reply = handler(put.request_id, item.value);
  if (reply.has_value())
    this->put_reply(put.request_id, reply->status_code, reply->message);
}

void SignalK::put_reply(const std::string &request_id, int status_code, const std::string &message) {
  if (!pending_puts_.take(request_id)) {
    ESP_LOGV(TAG, "No PUT %s waiting for a reply", request_id.c_str());
    return;
  }
  if (!is_connected())
    return;
  if (status_code >= 400)
    ESP_LOGW(TAG, "PUT %s refused (%d): %s", request_id.c_str(), status_code, message.c_str());
  send(put_reply_json(request_id, status_code, message));
}

void SignalK::on_receive_delta(JsonArray &arr) {
  // JsonArray arr = doc["updates"][0]["values"].as<JsonArray>();
  for (JsonVariant delta : arr) {
    if (!delta["path"].is<std::string>()) {
      continue;
    }
    auto path = delta["path"].as<std::string>();
    // bool found = false;
    // auto sensor = sensors_[path];

    // if (sensor == NULL)
    // {
    for (auto it = sensors_.begin(); it != sensors_.end(); ++it) {
      if ((*it)->get_path() == path) {
        set_sensor_value(*it, delta["value"]);
      }
    }
    // Exact key match was not found, lets try regexish matching
    for (auto it = sensors_.begin(); it != sensors_.end(); ++it) {
      if (match_path(path, (*it)->get_path())) {
        set_sensor_value(*it, delta["value"]);
      }
    }
    // Runtime listeners. Iterate over a snapshot of ids: a callback may add or remove listeners.
    std::vector<uint32_t> ids;
    for (const auto &l : listeners_) {
      if (match_path(path, l.path))
        ids.push_back(l.id);
    }
    for (uint32_t id : ids) {
      for (const auto &l : listeners_) {
        if (l.id == id) {
          SignalKListener callback = l.callback;  // the callback may remove itself
          callback(path, delta["value"].as<JsonVariantConst>());
          break;
        }
      }
    }
    // for (auto it = sensors_.begin(); it != sensors_.end(); ++it) {
    //   if (std::regex_match(path, std::regex((*it)->get_path()))) {
    //     set_sensor_value((*it), delta["value"]);
    //   }
    // }

    // if (sensor != NULL)
    // {
    //   set_sensor_value(sensor, delta["value"]);
    // }
  }
}

void SignalK::set_sensor_value(SignalkSubscriber *sensor, JsonVariant value) {
  if (sensor == NULL) {
    return;
  }
  sensor->set_value(value);
}

void SignalK::put_request(const std::string &path, const std::variant<double, std::string, bool> &value) {
  JsonDocument v;
  if (std::holds_alternative<double>(value)) {
    v.set(std::get<double>(value));
  } else if (std::holds_alternative<bool>(value)) {
    v.set(std::get<bool>(value));
  } else {
    v.set(std::get<std::string>(value));
  }
  put_request_json(path, v.as<JsonVariantConst>());
}

void SignalK::put_request_json(const std::string &path, JsonVariantConst value) {
  if (!is_connected()) {
    return;
  }
  JsonDocument doc;
  doc["context"] = "vessels.self";
  doc["requestId"] = generate_requestid();
  JsonObject put = doc["put"].to<JsonObject>();
  put["path"] = path;
  put["value"] = value;

  std::string output;
  serializeJson(doc, output);
  ESP_LOGD(TAG, "Put request: %s", output.c_str());
  send(output);
}

void SignalK::publish_delta(const std::string &path, const std::variant<double, std::string, bool> &value) {
  if (!is_connected()) {
    return;
  }
  JsonDocument doc;
  JsonArray updates = doc["updates"].to<JsonArray>();

  JsonObject update = updates.add<JsonObject>();

  // With a $source the server knows which client publishes the path, and forwards PUTs for it here.
  if (!source_.empty())
    update["$source"] = source_;

  // auto timestamp = iso_timestamp();
  // update["timestamp"] = timestamp;

  JsonArray values = update["values"].to<JsonArray>();
  JsonObject val = values.add<JsonObject>();
  val["path"] = path;
  if (std::holds_alternative<double>(value)) {
    val["value"] = std::get<double>(value);
  } else if (std::holds_alternative<bool>(value)) {
    val["value"] = std::get<bool>(value);
  } else {
    val["value"] = std::get<std::string>(value);
  }

  std::string output;
  serializeJson(doc, output);
  ESP_LOGD(TAG, "Publishing delta: %s", output.c_str());
  send(output);
}

bool SignalK::publish_meta_delta(const std::string &path, JsonVariantConst meta) {
  if (!is_connected()) {
    return false;
  }
  JsonDocument doc;
  JsonArray updates = doc["updates"].to<JsonArray>();

  JsonObject update = updates.add<JsonObject>();

  JsonArray metas = update["meta"].to<JsonArray>();
  JsonObject entry = metas.add<JsonObject>();
  entry["path"] = path;
  entry["value"] = meta;

  std::string output;
  serializeJson(doc, output);
  ESP_LOGD(TAG, "Publishing meta delta: %s", output.c_str());
  return send(output);
}

// Metadata on the server can be newer than what is compiled into the device (it may have been edited
// there), so the device only fills in what the server lacks and never overwrites a server value.
// The stream cannot tell us what the server has: with sendMeta it only delivers metadata together with
// a value, and writable paths often have none yet. So ask over HTTP, one subscriber per call.
// Covers both the entities that subscribe to a path and the paths that are only published.
void SignalK::sync_metadata() {
  if (http_busy())
    return;  // one request at a time; this runs again from loop()
  for (const auto *list : {&sensors_, &meta_sources_}) {
    for (auto *subscriber : *list) {
      if (!subscriber->needs_metadata_sync())
        continue;
      if (!subscriber->has_metadata() || subscriber->get_path().find('*') != std::string::npos) {
        subscriber->set_metadata_synced();  // nothing to send, or a wildcard has no single metadata
        continue;
      }
      this->sync_metadata_of(subscriber);
      return;
    }
  }
}

void SignalK::sync_metadata_of(SignalkSubscriber *subscriber) {
  const std::string path = subscriber->get_path();
  std::string url_path = path;
  std::replace(url_path.begin(), url_path.end(), '.', '/');
  if (this->start_http(HttpJob::METADATA, false, "/signalk/v1/api/vessels/self/" + url_path + "/meta"))
    http_meta_path_ = path;
  else
    metadata_next_attempt_at_ = sk_millis() + METADATA_RETRY_MS;
}

void SignalK::on_metadata_reply(const HttpResponse &response) {
  // The subscriber the request was for (looked up again: the reply comes in a later loop).
  for (const auto *list : {&sensors_, &meta_sources_}) {
    for (auto *subscriber : *list) {
      if (subscriber->get_path() != http_meta_path_ || !subscriber->needs_metadata_sync())
        continue;
      if (!this->apply_metadata_reply(subscriber, response))
        metadata_next_attempt_at_ = sk_millis() + METADATA_RETRY_MS;
      return;
    }
  }
}

bool SignalK::apply_metadata_reply(SignalkSubscriber *subscriber, const HttpResponse &response) {
  const std::string path = subscriber->get_path();
  JsonDocument server_meta;  // stays null when the server has no metadata for the path
  if (response.status_code == 200) {
    DeserializationError error = deserializeJson(server_meta, response.body);
    if (error || !server_meta.is<JsonObject>()) {
      ESP_LOGW(TAG, "Unreadable metadata for %s from server, retrying later", path.c_str());
      return false;
    }
  } else if (response.status_code != 404) {
    ESP_LOGW(TAG, "Could not read metadata for %s: HTTP %d, retrying later", path.c_str(), response.status_code);
    return false;
  }

  JsonDocument missing;
  JsonObject missing_obj = missing.to<JsonObject>();
  subscriber->metadata_missing_from(server_meta.as<JsonVariantConst>(), missing_obj);
  if (missing_obj.size() == 0) {
    ESP_LOGD(TAG, "Server already has all metadata for %s", path.c_str());
    subscriber->set_metadata_synced();
    return true;
  }
  if (!this->publish_meta_delta(path, missing_obj)) {
    return false;
  }
  subscriber->set_metadata_synced();
  return true;
}

// -------- HTTP worker --------
// The requests to the server (access request and its polling, the token check, login, metadata) run in a
// task of their own, one at a time. On the main loop, looking up a server's name that isn't on the network
// blocked for longer than the task watchdog allows: a device without a token restarted over and over while
// its server was away. A slow server froze the screen too.

bool SignalK::start_http(HttpJob job, bool post, const std::string &path, std::string body) {
  if (http_job_ != HttpJob::NONE)
    return false;
  HttpCall call;
  call.post = post;
  call.base = base_url();
  call.path = path;
  call.body = std::move(body);
  call.token = token_;
  call.tls = tls_;
  call.host = host_;
  call.port = port_;
  {
    std::lock_guard<std::mutex> lock(http_mutex_);
    if (!http_worker_running_) {
#ifdef USE_ESP32
      TaskHandle_t task = nullptr;
      if (xTaskCreate(
              [](void *self) {
                static_cast<SignalK *>(self)->http_worker_run();
                vTaskDelete(nullptr);
              },
              "signalk_http", HTTP_WORKER_STACK, this, 5, &task) != pdPASS) {
        ESP_LOGW(TAG, "Not enough memory for the HTTP worker, trying again later");
        return false;
      }
      http_task_ = task;
#else
      std::thread([this]() { this->http_worker_run(); }).detach();
#endif
      http_worker_running_ = true;
    }
    http_call_ = std::move(call);
#ifdef USE_ESP32
    xTaskNotifyGive(static_cast<TaskHandle_t>(http_task_));
#else
    http_cv_.notify_one();
#endif
  }
  http_job_ = job;
  http_base_ = base_url();
  http_token_ = token_;
  return true;
}

void SignalK::http_worker_run() {
  for (;;) {
    HttpCall call;
    {
#ifdef USE_ESP32
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(HTTP_WORKER_IDLE_MS));
      std::unique_lock<std::mutex> lock(http_mutex_);
#else
      std::unique_lock<std::mutex> lock(http_mutex_);
      http_cv_.wait_for(lock, std::chrono::milliseconds(HTTP_WORKER_IDLE_MS),
                        [this]() { return http_call_.has_value(); });
#endif
      if (!http_call_.has_value()) {
        // Idle: end. The next request starts the worker again.
        http_worker_running_ = false;
#ifdef USE_ESP32
        http_task_ = nullptr;
#endif
        return;
      }
      call = std::move(*http_call_);
      http_call_.reset();
    }
    HttpResponse reply = this->perform(call);
    std::lock_guard<std::mutex> lock(http_mutex_);
    http_reply_ = std::move(reply);
  }
}

void SignalK::poll_http() {
  if (http_job_ == HttpJob::NONE)
    return;
  std::optional<HttpResponse> reply;
  {
    std::lock_guard<std::mutex> lock(http_mutex_);
    reply.swap(http_reply_);
  }
  if (!reply.has_value())
    return;
  const HttpJob job = http_job_;
  http_job_ = HttpJob::NONE;
  // Another server was chosen or forgotten, the token changed, or the server presented another certificate
  // while the request was on its way: the reply is not about the server in use.
  if (http_base_ != base_url() || http_token_ != token_ || tls_refused_) {
    ESP_LOGD(TAG, "Dropped the reply of a request made before the server changed");
    return;
  }
  switch (job) {
    case HttpJob::LOGIN:
      this->on_login_reply(*reply);
      break;
    case HttpJob::ACCESS_REQUEST:
      this->on_access_request_reply(*reply);
      break;
    case HttpJob::ACCESS_POLL:
      this->on_access_poll_reply(*reply);
      break;
    case HttpJob::VALIDATE_TOKEN:
      this->on_validate_reply(*reply);
      break;
    case HttpJob::METADATA:
      this->on_metadata_reply(*reply);
      break;
    case HttpJob::NONE:
      break;
  }
}

}  // namespace signalk
}  // namespace esphome
