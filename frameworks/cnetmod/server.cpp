#include <cnetmod/config.hpp>
#include <cnetmod/json.hpp>
#include <brotli/encode.h>
#include <libdeflate.h>
#include <simdjson.h>
#include <csignal>
#ifdef __linux__
#include <sched.h>
#include <sys/stat.h>
#endif

import std;
import cnetmod.core.log;
import cnetmod.core.net_init;
import cnetmod.core.ssl;
import cnetmod.coro.cancel;
import cnetmod.coro.spawn;
import cnetmod.coro.task;
import cnetmod.coro.timer;
import cnetmod.executor.async_op;
import cnetmod.executor.pool;
import cnetmod.io.io_context;
import cnetmod.json;
import cnetmod.protocol.grpc;
import cnetmod.protocol.http;
import cnetmod.protocol.http.middleware.compress;
import cnetmod.protocol.postgresql;
import cnetmod.protocol.redis;
import cnetmod.protocol.websocket;
import cnetmod.utils.concurrent_containers.striped_hash_map;

namespace cn = cnetmod;
namespace grpc = cnetmod::grpc;
namespace http = cnetmod::http;
namespace pg = cnetmod::postgresql;
namespace redis = cnetmod::redis;
namespace ws = cnetmod::ws;

namespace arena {

struct rating {
  std::int64_t score{};
  std::int64_t count{};
};

struct item {
  std::int64_t id{};
  std::string name;
  std::string category;
  std::int64_t price{};
  std::int64_t quantity{};
  bool active{};
  std::vector<std::string> tags;
  rating rating_value;
  std::optional<std::int64_t> total;
};

struct item_list {
  std::vector<item> items;
  std::size_t count{};
};

// Serialization view over a dataset item: the response is still serialized
// per request, but without copying each item's strings and tags first.
struct item_view {
  std::int64_t id{};
  std::string_view name;
  std::string_view category;
  std::int64_t price{};
  std::int64_t quantity{};
  bool active{};
  std::span<const std::string> tags;
  rating rating_value;
  std::int64_t total{};
};

struct item_view_list {
  std::span<const item_view> items;
  std::size_t count{};
};

template <typename Builder>
void tag_invoke(simdjson::serialize_tag, Builder &out,
                const rating &value) {
  out.start_object();
  out.append_key_value("score", value.score);
  out.append_comma();
  out.append_key_value("count", value.count);
  out.end_object();
}

template <typename Builder>
void tag_invoke(simdjson::serialize_tag, Builder &out,
                const item_view &value) {
  out.start_object();
  out.append_key_value("id", value.id);
  out.append_comma();
  out.append_key_value("name", value.name);
  out.append_comma();
  out.append_key_value("category", value.category);
  out.append_comma();
  out.append_key_value("price", value.price);
  out.append_comma();
  out.append_key_value("quantity", value.quantity);
  out.append_comma();
  out.append_key_value("active", value.active);
  out.append_comma();
  out.append_key_value("tags", value.tags);
  out.append_comma();
  out.append_key_value("rating", value.rating_value);
  out.append_comma();
  out.append_key_value("total", value.total);
  out.end_object();
}

template <typename Builder>
void tag_invoke(simdjson::serialize_tag, Builder &out,
                const item_view_list &value) {
  out.start_object();
  out.append_key_value("items", value.items);
  out.append_comma();
  out.append_key_value("count", value.count);
  out.end_object();
}

// One /async-db row, borrowed from the query result: the text columns are
// views and the jsonb tags column is embedded as Postgres rendered it.
struct database_item {
  std::int64_t id{};
  std::string_view name;
  std::string_view category;
  std::int64_t price{};
  std::int64_t quantity{};
  bool active{};
  cnetmod::json::raw_json tags{"[]"};
  rating rating_value;
};

struct database_item_list {
  std::span<const database_item> items;
  std::size_t count{};
};

struct item_update {
  std::string name;
  std::int64_t price{};
  std::int64_t quantity{};
};

struct user {
  std::int64_t id{};
  std::string name;
  std::string email;
  std::string plan;
};

} // namespace arena

CNETMOD_JSON(arena::rating, CNETMOD_JSON_FIELD(score),
             CNETMOD_JSON_FIELD(count))

template <> struct cnetmod::json::document_traits<arena::item> {
  using _cnetmod_json_type = arena::item;

  static constexpr auto fields() {
    return std::tuple{
        cnetmod::json::field("id", &_cnetmod_json_type::id),
        cnetmod::json::field("name", &_cnetmod_json_type::name),
        cnetmod::json::field("category", &_cnetmod_json_type::category),
        cnetmod::json::field("price", &_cnetmod_json_type::price),
        cnetmod::json::field("quantity", &_cnetmod_json_type::quantity),
        cnetmod::json::field("active", &_cnetmod_json_type::active),
        cnetmod::json::field("tags", &_cnetmod_json_type::tags),
        cnetmod::json::field("rating", &_cnetmod_json_type::rating_value),
        cnetmod::json::field("total", &_cnetmod_json_type::total)};
  }
};

CNETMOD_JSON(arena::item_list, CNETMOD_JSON_FIELD(items),
             CNETMOD_JSON_FIELD(count))

template <> struct cnetmod::json::document_traits<arena::database_item> {
  using _cnetmod_json_type = arena::database_item;

  static constexpr auto fields() {
    return std::tuple{
        cnetmod::json::field("id", &_cnetmod_json_type::id),
        cnetmod::json::field("name", &_cnetmod_json_type::name),
        cnetmod::json::field("category", &_cnetmod_json_type::category),
        cnetmod::json::field("price", &_cnetmod_json_type::price),
        cnetmod::json::field("quantity", &_cnetmod_json_type::quantity),
        cnetmod::json::field("active", &_cnetmod_json_type::active),
        cnetmod::json::field("tags", &_cnetmod_json_type::tags),
        cnetmod::json::field("rating", &_cnetmod_json_type::rating_value)};
  }
};

CNETMOD_JSON(arena::database_item_list, CNETMOD_JSON_FIELD(items),
             CNETMOD_JSON_FIELD(count))

CNETMOD_JSON(arena::item_update, CNETMOD_JSON_FIELD(name),
             CNETMOD_JSON_FIELD(price), CNETMOD_JSON_FIELD(quantity))

CNETMOD_JSON(arena::user, CNETMOD_JSON_FIELD(id), CNETMOD_JSON_FIELD(name),
             CNETMOD_JSON_FIELD(email), CNETMOD_JSON_FIELD(plan))

namespace {

[[nodiscard]] auto parse_integer(std::string_view text) noexcept
    -> std::int64_t {
  std::int64_t value{};
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  return error == std::errc{} && end == text.data() + text.size() ? value : 0;
}

[[nodiscard]] auto sum_query(std::string_view query) noexcept -> std::int64_t {
  std::int64_t sum{};
  while (!query.empty()) {
    const auto separator = query.find('&');
    const auto field = query.substr(0, separator);
    const auto equals = field.find('=');
    if (equals != std::string_view::npos)
      sum += parse_integer(field.substr(equals + 1));
    if (separator == std::string_view::npos)
      break;
    query.remove_prefix(separator + 1);
  }
  return sum;
}

[[nodiscard]] auto query_integer(std::string_view query, std::string_view name,
                                 std::int64_t fallback) noexcept
    -> std::int64_t {
  while (!query.empty()) {
    const auto separator = query.find('&');
    const auto field = query.substr(0, separator);
    const auto equals = field.find('=');
    if (equals != std::string_view::npos && field.substr(0, equals) == name)
      return parse_integer(field.substr(equals + 1));
    if (separator == std::string_view::npos)
      break;
    query.remove_prefix(separator + 1);
  }
  return fallback;
}

[[nodiscard]] auto parse_database_url(std::string_view url)
    -> std::optional<pg::connection_options> {
  constexpr std::string_view scheme{"postgres://"};
  if (!url.starts_with(scheme))
    return std::nullopt;
  url.remove_prefix(scheme.size());

  const auto at = url.find('@');
  const auto slash = at == std::string_view::npos ? std::string_view::npos
                                                  : url.find('/', at + 1);
  if (at == std::string_view::npos || slash == std::string_view::npos)
    return std::nullopt;

  const auto credentials = url.substr(0, at);
  const auto separator = credentials.find(':');
  if (separator == std::string_view::npos)
    return std::nullopt;

  auto authority = url.substr(at + 1, slash - at - 1);
  auto database = url.substr(slash + 1);
  if (database.empty())
    return std::nullopt;

  pg::connection_options result;
  result.username = credentials.substr(0, separator);
  result.password = credentials.substr(separator + 1);
  result.database = database;
  result.tls = pg::tls_mode::disable;
  result.application_name = "cnetmod-httparena";
  result.maximum_connect_attempts = 1;

  const auto colon = authority.rfind(':');
  if (colon == std::string_view::npos)
    result.host = authority;
  else {
    result.host = authority.substr(0, colon);
    unsigned port{};
    const auto port_text = authority.substr(colon + 1);
    const auto [end, error] = std::from_chars(
        port_text.data(), port_text.data() + port_text.size(), port);
    if (error != std::errc{} || end != port_text.data() + port_text.size() ||
        port == 0 || port > std::numeric_limits<std::uint16_t>::max())
      return std::nullopt;
    result.port = static_cast<std::uint16_t>(port);
  }
  if (result.host.empty() || result.username.empty())
    return std::nullopt;
  return result;
}

class postgres_shards {
public:
  explicit postgres_shards(cn::server_context &runtime) {
    const auto *database_url = std::getenv("DATABASE_URL");
    if (database_url == nullptr)
      return;
    auto connection = parse_database_url(database_url);
    if (!connection) {
      logger::error{"invalid DATABASE_URL"};
      return;
    }

    auto workers = runtime.worker_ios();
    auto connection_limit = std::size_t{256};
    if (const auto *configured = std::getenv("DATABASE_MAX_CONN")) {
      const auto text = std::string_view{configured};
      const auto [end, error] = std::from_chars(
          text.data(), text.data() + text.size(), connection_limit);
      if (error != std::errc{} || end != text.data() + text.size() ||
          connection_limit == 0)
        connection_limit = 256;
    }

    const auto per_worker =
        std::max(std::size_t{1},
                 connection_limit / std::max(std::size_t{1}, workers.size()));
    shards_.reserve(workers.size());
    for (auto *worker : workers) {
      pg::connection_pool_options options;
      options.connection = *connection;
      options.minimum_connections = 1;
      options.maximum_connections = per_worker;
      options.acquire_timeout = std::chrono::milliseconds{5000};
      shards_.push_back({worker, std::make_unique<pg::connection_pool>(
                                     *worker, std::move(options))});
    }
  }

  [[nodiscard]] auto for_context(cn::io_context &context) noexcept
      -> pg::connection_pool * {
    for (auto &shard : shards_)
      if (shard.context == &context)
        return shard.pool.get();
    return nullptr;
  }

private:
  struct shard {
    cn::io_context *context{};
    std::unique_ptr<pg::connection_pool> pool;
  };
  std::vector<shard> shards_;
};

class redis_cache {
public:
  explicit redis_cache(cn::server_context &runtime) {
    const auto *redis_url = std::getenv("REDIS_URL");
    if (redis_url == nullptr)
      return;
    auto url = std::string_view{redis_url};
    constexpr std::string_view scheme{"redis://"};
    if (!url.starts_with(scheme))
      return;
    url.remove_prefix(scheme.size());

    redis::pool_params options;
    const auto colon = url.rfind(':');
    if (colon == std::string_view::npos)
      options.host = url;
    else {
      options.host = url.substr(0, colon);
      unsigned port{};
      const auto text = url.substr(colon + 1);
      const auto [end, error] =
          std::from_chars(text.data(), text.data() + text.size(), port);
      if (error != std::errc{} || end != text.data() + text.size() ||
          port == 0 || port > std::numeric_limits<std::uint16_t>::max())
        return;
      options.port = static_cast<std::uint16_t>(port);
    }
    options.initial_size = 1;
    options.max_size = 8;
    options.connect_timeout = std::chrono::seconds{2};
    options.pool_timeout = std::chrono::seconds{2};
    for (auto *worker : runtime.worker_ios())
      shards_.push_back(
          {worker, std::make_unique<redis::connection_pool>(*worker, options)});
  }

  [[nodiscard]] auto enabled() const noexcept -> bool {
    return !shards_.empty();
  }

  void start() {
    for (auto &shard : shards_)
      cn::spawn(*shard.context, shard.pool->async_run());
  }

  // L1: process-wide, shared by every worker so a write on one worker is
  // visible to all others as soon as it erases the entry.
  [[nodiscard]] auto local(std::int64_t id, bool user) const
      -> std::shared_ptr<const std::string> {
    auto found = (user ? users_ : items_).find(id);
    if (!found || std::chrono::steady_clock::now() >= found->expires)
      return {};
    return std::move(found->body);
  }

  void store_local(std::int64_t id, bool user, std::string body,
                   std::chrono::steady_clock::duration ttl) {
    (user ? users_ : items_)
        .insert_or_assign(
            id, local_entry{std::make_shared<const std::string>(std::move(body)),
                            std::chrono::steady_clock::now() + ttl});
  }

  void erase_local(std::int64_t id) { (void)items_.erase(id); }

  auto get(cn::io_context &context, std::string_view key)
      -> cn::task<std::optional<std::string>> {
    if (!l2_)
      co_return std::nullopt;
    auto *pool = for_context(context);
    if (pool == nullptr)
      co_return std::nullopt;
    auto lease = co_await pool->async_get_connection();
    if (!lease)
      co_return std::nullopt;
    auto reply = co_await lease->get().cmd({"GET", key});
    if (!reply || reply->empty() || reply->front().is_null() ||
        reply->front().is_error())
      co_return std::nullopt;
    co_return reply->front().value;
  }

  auto set(cn::io_context &context, std::string_view key,
           std::string_view value, std::chrono::seconds ttl) -> cn::task<void> {
    if (!l2_)
      co_return;
    auto *pool = for_context(context);
    if (pool == nullptr)
      co_return;
    auto lease = co_await pool->async_get_connection();
    if (!lease)
      co_return;
    const auto seconds = std::to_string(ttl.count());
    (void)co_await lease->get().cmd({"SET", key, value, "EX", seconds});
  }

  auto erase(cn::io_context &context, std::string_view key) -> cn::task<void> {
    if (!l2_)
      co_return;
    auto *pool = for_context(context);
    if (pool == nullptr)
      co_return;
    auto lease = co_await pool->async_get_connection();
    if (!lease)
      co_return;
    (void)co_await lease->get().cmd({"DEL", key});
  }

private:
  struct shard {
    cn::io_context *context{};
    std::unique_ptr<redis::connection_pool> pool;
  };

  struct local_entry {
    std::shared_ptr<const std::string> body;
    std::chrono::steady_clock::time_point expires;
  };

  using local_map =
      cn::concurrent_containers::striped_hash_map<std::int64_t, local_entry>;
  local_map items_{16384U, 64U};
  local_map users_{1024U, 16U};
  // Redis as a second tier is opt-in (CACHE_L2=redis). The profile allows an
  // in-process-only cache, and the shared cache container runs Redis with
  // four I/O threads on a two-thread cpuset, which stalls replies for tens of
  // milliseconds once eight clients are active.
  bool l2_ = [] {
    const auto *configured = std::getenv("CACHE_L2");
    return configured != nullptr && std::string_view{configured} == "redis";
  }();

  [[nodiscard]] auto for_context(cn::io_context &context) noexcept
      -> redis::connection_pool * {
    for (auto &shard : shards_)
      if (shard.context == &context)
        return shard.pool.get();
    return nullptr;
  }

  std::vector<shard> shards_;
};

template <typename Body>
void respond_json(http::request_context &request, const Body &body) {
  request.resp()
      .set_status(http::status::ok)
      .set_header("Content-Type", "application/json; charset=utf-8");
  const auto encoded = request.resp().generate_body([&](std::string &output) {
    return cnetmod::json::write_to(output, body);
  });
  if (!encoded)
    request.text(http::status::internal_server_error, "serialization failed");
}

void respond_database_result(http::request_context &request,
                             arena::database_item_list output = {}) {
  respond_json(request, output);
}

auto async_database(http::request_context &request, postgres_shards &database)
    -> cn::task<void> {
  auto *pool = database.for_context(request.io_ctx());
  if (pool == nullptr) {
    respond_database_result(request);
    co_return;
  }

  const auto minimum = query_integer(request.query_string(), "min", 10);
  const auto maximum = query_integer(request.query_string(), "max", 50);
  const auto limit =
      std::clamp(query_integer(request.query_string(), "limit", 50),
                 std::int64_t{1}, std::int64_t{50});

  auto lease = co_await pool->acquire();
  if (!lease) {
    respond_database_result(request);
    co_return;
  }

  auto result = co_await lease->get().execute(pg::with_params(
      "SELECT id, name, category, price, quantity, active, tags, "
      "rating_score, rating_count FROM items "
      "WHERE price BETWEEN $1 AND $2 LIMIT $3",
      {pg::param_value::from_int(minimum), pg::param_value::from_int(maximum),
       pg::param_value::from_int(limit)}));
  if (result.is_err()) {
    lease->discard();
    respond_database_result(request);
    co_return;
  }

  // LIMIT is clamped to 50, so the rows fit a fixed buffer.
  std::array<arena::database_item, 50> items{};
  std::size_t count = 0;
  for (const auto &row : result.rows) {
    if (row.size() != 9 || count == items.size())
      continue;
    items[count++] = {.id = row[0].get_int64(),
                      .name = row[1].get_string(),
                      .category = row[2].get_string(),
                      .price = row[3].get_int64(),
                      .quantity = row[4].get_int64(),
                      .active = row[5].get_int64() != 0,
                      // jsonb text from the server is always valid JSON.
                      .tags = {row[6].get_string()},
                      .rating_value = {.score = row[7].get_int64(),
                                       .count = row[8].get_int64()}};
  }
  respond_database_result(
      request, {.items = std::span{items}.first(count), .count = count});
}

void append_html_escaped(std::string &out, std::string_view text) {
  std::size_t start = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    std::string_view replacement;
    switch (text[i]) {
    case '&':
      replacement = "&amp;";
      break;
    case '<':
      replacement = "&lt;";
      break;
    case '>':
      replacement = "&gt;";
      break;
    case '"':
      replacement = "&quot;";
      break;
    case '\'':
      replacement = "&#x27;";
      break;
    default:
      continue;
    }
    if (i > start)
      out.append(text.data() + start, i - start);
    out.append(replacement);
    start = i + 1;
  }
  if (start < text.size())
    out.append(text.data() + start, text.size() - start);
}

auto fortunes_handler(http::request_context &request, postgres_shards &database)
    -> cn::task<void> {
  auto *pool = database.for_context(request.io_ctx());
  if (pool == nullptr) {
    request.text(http::status::service_unavailable, "database unavailable");
    co_return;
  }

  auto lease = co_await pool->acquire();
  if (!lease) {
    request.text(http::status::service_unavailable, "database unavailable");
    co_return;
  }

  auto result = co_await lease->get().execute("SELECT id, message FROM fortune");
  if (result.is_err()) {
    lease->discard();
    request.text(http::status::internal_server_error, "database query failed");
    co_return;
  }

  std::vector<std::pair<std::int64_t, std::string_view>> rows;
  rows.reserve(result.rows.size() + 1U);
  for (const auto &row : result.rows) {
    if (row.size() < 2)
      continue;
    rows.emplace_back(row[0].get_int64(), row[1].get_string());
  }
  rows.emplace_back(0, "Additional fortune added at request time.");

  std::ranges::sort(rows, [](const auto &lhs, const auto &rhs) noexcept {
    return lhs.second < rhs.second;
  });

  std::string html;
  html.reserve(rows.size() * 140U + 256U);
  html.append("<!DOCTYPE html><html><head><title>Fortunes</title></head>"
              "<body><table><tr><th>id</th><th>message</th></tr>");
  std::array<char, 32> id_buf{};
  for (const auto &[id, message] : rows) {
    html.append("<tr><td>");
    const auto [end, ec] =
        std::to_chars(id_buf.data(), id_buf.data() + id_buf.size(), id);
    if (ec == std::errc{})
      html.append(id_buf.data(), static_cast<std::size_t>(end - id_buf.data()));
    html.append("</td><td>");
    append_html_escaped(html, message);
    html.append("</td></tr>");
  }
  html.append("</table></body></html>");

  request.resp()
      .set_status(http::status::ok)
      .set_header("Content-Type", "text/html; charset=utf-8")
      .set_body(std::move(html));
}

[[nodiscard]] auto database_item_from_row(const pg::row &row)
    -> std::optional<arena::item> {
  if (row.size() != 9)
    return std::nullopt;
  auto tags =
      cnetmod::json::parse<std::vector<std::string>>(row[6].get_string());
  if (!tags)
    return std::nullopt;
  arena::item result{.id = row[0].get_int64(),
                     .name = std::string{row[1].get_string()},
                     .category = std::string{row[2].get_string()},
                     .price = row[3].get_int64(),
                     .quantity = row[4].get_int64(),
                     .active = row[5].get_int64() != 0,
                     .tags = std::move(*tags),
                     .rating_value = {.score = row[7].get_int64(),
                                      .count = row[8].get_int64()}};
  result.total = result.price * result.quantity;
  return result;
}

[[nodiscard]] auto verified_user(const http::request_context &request)
    -> std::string_view {
  return request.get_header("X-User-Id");
}

auto api_item_get(http::request_context &request, postgres_shards &database,
                  redis_cache &cache) -> cn::task<void> {
  if (verified_user(request).empty()) {
    request.text(http::status::unauthorized, "unauthorized");
    co_return;
  }
  const auto id = parse_integer(request.param("id"));
  if (auto local = cache.local(id, false)) {
    request.resp().set_header("X-Cache", "HIT");
    request.json(http::status::ok, *local);
    co_return;
  }
  const auto key = std::format("httparena:item:{}", id);
  if (auto cached = co_await cache.get(request.io_ctx(), key)) {
    request.resp().set_header("X-Cache", "HIT");
    request.json(http::status::ok, *cached);
    cache.store_local(id, false, std::move(*cached), std::chrono::seconds{1});
    co_return;
  }

  request.resp().set_header("X-Cache", "MISS");
  auto *pool = database.for_context(request.io_ctx());
  if (pool == nullptr) {
    request.text(http::status::service_unavailable, "database unavailable");
    co_return;
  }
  auto lease = co_await pool->acquire();
  if (!lease) {
    request.text(http::status::service_unavailable, "database unavailable");
    co_return;
  }
  auto rows = co_await lease->get().execute(pg::with_params(
      "SELECT id, name, category, price, quantity, active, tags, "
      "rating_score, rating_count FROM items WHERE id = $1",
      {pg::param_value::from_int(id)}));
  if (rows.is_err() || rows.rows.empty()) {
    request.text(http::status::not_found, "item not found");
    co_return;
  }
  auto item = database_item_from_row(rows.rows.front());
  auto encoded =
      item ? cnetmod::json::write(*item)
           : std::unexpected(std::make_error_code(std::errc::invalid_argument));
  if (!encoded) {
    request.text(http::status::internal_server_error, "serialization failed");
    co_return;
  }
  co_await cache.set(request.io_ctx(), key, *encoded, std::chrono::seconds{1});
  request.json(http::status::ok, *encoded);
  cache.store_local(id, false, std::move(*encoded), std::chrono::seconds{1});
}

auto api_item_update(http::request_context &request, postgres_shards &database,
                     redis_cache &cache) -> cn::task<void> {
  if (verified_user(request).empty()) {
    request.text(http::status::unauthorized, "unauthorized");
    co_return;
  }
  auto input = cnetmod::json::parse<arena::item_update>(request.body());
  if (!input) {
    request.text(http::status::bad_request, "invalid item update");
    co_return;
  }
  const auto id = parse_integer(request.param("id"));
  auto *pool = database.for_context(request.io_ctx());
  if (pool != nullptr) {
    auto lease = co_await pool->acquire();
    if (lease) {
      (void)co_await lease->get().execute(pg::with_params(
          "UPDATE items SET name = $1, price = $2, quantity = $3 "
          "WHERE id = $4",
          {pg::param_value::from_string(std::move(input->name)),
           pg::param_value::from_int(input->price),
           pg::param_value::from_int(input->quantity),
           pg::param_value::from_int(id)}));
    }
  }
  // Clear L2 first so a concurrent L1 miss cannot refill L1 from a stale L2.
  co_await cache.erase(request.io_ctx(), std::format("httparena:item:{}", id));
  cache.erase_local(id);
  request.resp()
      .set_status(http::status::no_content)
      .set_body(std::string_view{});
}

auto api_me(http::request_context &request, postgres_shards &database,
            redis_cache &cache) -> cn::task<void> {
  const auto identity = verified_user(request);
  if (identity.empty()) {
    request.text(http::status::unauthorized, "unauthorized");
    co_return;
  }
  const auto id = parse_integer(identity);
  if (auto local = cache.local(id, true)) {
    request.resp().set_header("X-Cache", "HIT");
    request.json(http::status::ok, *local);
    co_return;
  }
  const auto key = std::format("httparena:user:{}", id);
  if (auto cached = co_await cache.get(request.io_ctx(), key)) {
    request.resp().set_header("X-Cache", "HIT");
    request.json(http::status::ok, *cached);
    cache.store_local(id, true, std::move(*cached), std::chrono::seconds{30});
    co_return;
  }

  auto *pool = database.for_context(request.io_ctx());
  if (pool == nullptr) {
    request.text(http::status::service_unavailable, "database unavailable");
    co_return;
  }
  auto lease = co_await pool->acquire();
  if (!lease) {
    request.text(http::status::service_unavailable, "database unavailable");
    co_return;
  }
  auto rows = co_await lease->get().execute(
      pg::with_params("SELECT id, name, email, plan FROM users WHERE id = $1",
                      {pg::param_value::from_int(id)}));
  if (rows.is_err() || rows.rows.empty() || rows.rows.front().size() != 4) {
    request.text(http::status::not_found, "user not found");
    co_return;
  }
  const auto &row = rows.rows.front();
  arena::user output{.id = row[0].get_int64(),
                     .name = std::string{row[1].get_string()},
                     .email = std::string{row[2].get_string()},
                     .plan = std::string{row[3].get_string()}};
  auto encoded = cnetmod::json::write(output);
  if (!encoded) {
    request.text(http::status::internal_server_error, "serialization failed");
    co_return;
  }
  request.resp().set_header("X-Cache", "MISS");
  co_await cache.set(request.io_ctx(), key, *encoded, std::chrono::seconds{30});
  request.json(http::status::ok, *encoded);
  cache.store_local(id, true, std::move(*encoded), std::chrono::seconds{30});
}

void respond_integer(http::request_context &request, std::int64_t value) {
  std::array<char, 32> storage{};
  const auto [end, error] =
      std::to_chars(storage.data(), storage.data() + storage.size(), value);
  if (error != std::errc{}) {
    request.text(http::status::internal_server_error, "conversion failed");
    return;
  }
  request.text(http::status::ok,
               std::string_view{storage.data(), static_cast<std::size_t>(
                                                    end - storage.data())});
}

void baseline(http::request_context &request) {
  auto sum = sum_query(request.query_string());
  if (request.method_enum() == http::http_method::POST)
    sum += parse_integer(request.body());
  respond_integer(request, sum);
}

[[nodiscard]] auto load_dataset()
    -> std::expected<std::vector<arena::item>, std::error_code> {
  std::ifstream input{"/data/dataset.json", std::ios::binary};
  if (!input)
    return std::unexpected(
        std::make_error_code(std::errc::no_such_file_or_directory));

  std::string source{std::istreambuf_iterator<char>{input}, {}};
  return cnetmod::json::parse<std::vector<arena::item>>(source);
}

[[nodiscard]] auto accepts_encoding(std::string_view header,
                                    std::string_view token) noexcept -> bool {
  if (header.empty())
    return false;
  std::size_t pos = 0;
  while (pos < header.size()) {
    const auto comma = header.find(',', pos);
    auto part = header.substr(pos, comma == std::string_view::npos
                                       ? std::string_view::npos
                                       : comma - pos);
    while (!part.empty() && (part.front() == ' ' || part.front() == '\t'))
      part.remove_prefix(1);
    const auto semi = part.find(';');
    auto name = part.substr(0, semi);
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t'))
      name.remove_suffix(1);
    if (name.size() == token.size()) {
      bool match = true;
      for (std::size_t i = 0; i < token.size(); ++i) {
        const auto c = static_cast<unsigned char>(name[i]);
        const auto lower =
            (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
        if (lower != token[i]) {
          match = false;
          break;
        }
      }
      if (match) {
        if (semi == std::string_view::npos)
          return true;
        const auto params = part.substr(semi + 1);
        if (params.find("q=0") == std::string_view::npos ||
            params.find("q=0.") != std::string_view::npos)
          return true;
      }
    }
    if (comma == std::string_view::npos)
      break;
    pos = comma + 1;
  }
  return false;
}

[[nodiscard]] auto compress_gzip_fast(std::string_view input,
                                      std::string &output,
                                      int level = 1) -> bool {
  struct compressor_holder {
    libdeflate_compressor *ptr{};
    int lvl{};
    ~compressor_holder() {
      if (ptr)
        libdeflate_free_compressor(ptr);
    }
    auto get(int l) -> libdeflate_compressor * {
      if (!ptr || lvl != l) {
        if (ptr)
          libdeflate_free_compressor(ptr);
        ptr = libdeflate_alloc_compressor(l);
        lvl = l;
      }
      return ptr;
    }
  };
  thread_local compressor_holder holder;
  auto *comp = holder.get(level);
  if (!comp)
    return false;
  const auto bound = libdeflate_gzip_compress_bound(comp, input.size());
  output.resize(bound);
  const auto written = libdeflate_gzip_compress(
      comp, input.data(), input.size(), output.data(), bound);
  if (written == 0) {
    output.clear();
    return false;
  }
  output.resize(written);
  return true;
}

[[nodiscard]] auto compress_brotli_fast(std::string_view input,
                                        std::string &output,
                                        int quality = 1) -> bool {
  auto bound = BrotliEncoderMaxCompressedSize(input.size());
  if (bound == 0)
    bound = input.size() + 64U;
  output.resize(bound);
  std::size_t out_size = bound;
  const auto ok = BrotliEncoderCompress(
      quality, BROTLI_DEFAULT_WINDOW, BROTLI_MODE_TEXT, input.size(),
      reinterpret_cast<const std::uint8_t *>(input.data()), &out_size,
      reinterpret_cast<std::uint8_t *>(output.data()));
  if (ok != BROTLI_TRUE) {
    output.clear();
    return false;
  }
  output.resize(out_size);
  return true;
}

struct cached_static_file {
  std::string full_path;
  std::string content_type;
  std::string plain;
  std::string gzip;
  std::string br;
  std::int64_t mtime_sec{};
  std::int64_t mtime_nsec{};
  std::uint64_t file_size{};
  std::chrono::steady_clock::time_point last_checked{};
};

struct sv_hash {
  using is_transparent = void;
  auto operator()(std::string_view sv) const noexcept -> std::size_t {
    return std::hash<std::string_view>{}(sv);
  }
};

struct sv_equal {
  using is_transparent = void;
  auto operator()(std::string_view a, std::string_view b) const noexcept
      -> bool {
    return a == b;
  }
};

class static_file_cache {
public:
  explicit static_file_cache(std::string root) : root_(std::move(root)) {}

  void serve(http::request_context &request) const {
    auto rel = request.param("filepath");
    while (!rel.empty() && rel.front() == '/')
      rel.remove_prefix(1);
    if (rel.empty() || rel.find("..") != std::string_view::npos ||
        rel.find('\0') != std::string_view::npos) {
      request.text(http::status::not_found, "not found");
      return;
    }

    // Per-worker lock-free cache: zero mutexes, zero atomic refcounts,
    // zero per-request string allocations on cache hit.
    thread_local std::unordered_map<std::string, cached_static_file, sv_hash,
                                    sv_equal>
        local_entries;

    auto it = local_entries.find(rel);
    const auto now = std::chrono::steady_clock::now();
    constexpr auto k_recheck_interval = std::chrono::milliseconds{100};

    if (it != local_entries.end() &&
        (now - it->second.last_checked) < k_recheck_interval) {
      emit_entry(request, it->second);
      return;
    }

    const std::string *path_ptr = nullptr;
    thread_local std::string temp_path;
    if (it != local_entries.end()) {
      path_ptr = &it->second.full_path;
    } else {
      temp_path.clear();
      temp_path.reserve(root_.size() + 1U + rel.size());
      temp_path.append(root_);
      temp_path.push_back('/');
      temp_path.append(rel);
      path_ptr = &temp_path;
    }

#ifdef __linux__
    struct stat st {};
    if (::stat(path_ptr->c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
      if (it != local_entries.end())
        local_entries.erase(it);
      request.text(http::status::not_found, "not found");
      return;
    }
    const auto mtime_sec = static_cast<std::int64_t>(st.st_mtim.tv_sec);
    const auto mtime_nsec = static_cast<std::int64_t>(st.st_mtim.tv_nsec);
    const auto file_size = static_cast<std::uint64_t>(st.st_size);
#else
    std::error_code ec;
    if (!std::filesystem::is_regular_file(*path_ptr, ec)) {
      if (it != local_entries.end())
        local_entries.erase(it);
      request.text(http::status::not_found, "not found");
      return;
    }
    const auto mtime_sec = std::int64_t{0};
    const auto mtime_nsec = std::int64_t{0};
    const auto file_size =
        static_cast<std::uint64_t>(std::filesystem::file_size(*path_ptr, ec));
#endif

    if (it != local_entries.end() && it->second.mtime_sec == mtime_sec &&
        it->second.mtime_nsec == mtime_nsec &&
        it->second.file_size == file_size) {
      it->second.last_checked = now;
      emit_entry(request, it->second);
      return;
    }

    std::ifstream file{*path_ptr, std::ios::binary};
    if (!file) {
      request.text(http::status::not_found, "not found");
      return;
    }
    cached_static_file fresh;
    fresh.full_path = *path_ptr;
    fresh.content_type = std::string{mime_type_for(rel)};
    fresh.plain.resize(static_cast<std::size_t>(file_size));
    if (file_size > 0 &&
        !file.read(fresh.plain.data(),
                   static_cast<std::streamsize>(file_size))) {
      request.text(http::status::internal_server_error, "read failed");
      return;
    }
    fresh.mtime_sec = mtime_sec;
    fresh.mtime_nsec = mtime_nsec;
    fresh.file_size = file_size;
    fresh.last_checked = now;

    if (is_compressible_ext(rel) && fresh.plain.size() >= 128U) {
      std::string gz;
      if (compress_gzip_fast(fresh.plain, gz, 6) &&
          gz.size() < fresh.plain.size())
        fresh.gzip = std::move(gz);
      std::string br;
      if (compress_brotli_fast(fresh.plain, br, 5) &&
          br.size() < fresh.plain.size())
        fresh.br = std::move(br);
    }

    if (it != local_entries.end()) {
      it->second = std::move(fresh);
      emit_entry(request, it->second);
    } else {
      auto [inserted, _] =
          local_entries.emplace(std::string{rel}, std::move(fresh));
      emit_entry(request, inserted->second);
    }
  }

private:
  static void emit_entry(http::request_context &request,
                         const cached_static_file &entry) {
    const auto ae = request.get_header("accept-encoding");
    request.resp()
        .set_status(http::status::ok)
        .set_header("Content-Type", entry.content_type);
    if (!entry.br.empty() && accepts_encoding(ae, "br")) {
      request.resp()
          .set_header("Content-Encoding", "br")
          .set_header("Vary", "Accept-Encoding")
          .set_body(std::string_view{entry.br});
    } else if (!entry.gzip.empty() && accepts_encoding(ae, "gzip")) {
      request.resp()
          .set_header("Content-Encoding", "gzip")
          .set_header("Vary", "Accept-Encoding")
          .set_body(std::string_view{entry.gzip});
    } else {
      request.resp().set_body(std::string_view{entry.plain});
    }
  }

  [[nodiscard]] static auto mime_type_for(std::string_view path) noexcept
      -> std::string_view {
    const auto dot = path.rfind('.');
    if (dot == std::string_view::npos)
      return "application/octet-stream";
    const auto ext = path.substr(dot);
    if (ext == ".css")
      return "text/css; charset=utf-8";
    if (ext == ".js")
      return "application/javascript; charset=utf-8";
    if (ext == ".html" || ext == ".htm")
      return "text/html; charset=utf-8";
    if (ext == ".json")
      return "application/json; charset=utf-8";
    if (ext == ".svg")
      return "image/svg+xml";
    if (ext == ".webp")
      return "image/webp";
    if (ext == ".woff2")
      return "font/woff2";
    if (ext == ".png")
      return "image/png";
    if (ext == ".jpg" || ext == ".jpeg")
      return "image/jpeg";
    if (ext == ".txt")
      return "text/plain; charset=utf-8";
    return "application/octet-stream";
  }

  [[nodiscard]] static auto is_compressible_ext(std::string_view path) noexcept
      -> bool {
    const auto dot = path.rfind('.');
    if (dot == std::string_view::npos)
      return false;
    const auto ext = path.substr(dot);
    return ext == ".css" || ext == ".js" || ext == ".html" || ext == ".htm" ||
           ext == ".json" || ext == ".svg" || ext == ".txt" || ext == ".xml";
  }

  std::string root_;
};

struct prepared_json_item {
  std::string pre_total; // {"id":...,"rating":{...},"total":
  std::int64_t price_x_qty{};
};

[[nodiscard]] auto
prepare_json_items(const std::vector<arena::item> &dataset)
    -> std::vector<prepared_json_item> {
  std::vector<prepared_json_item> out;
  out.reserve(dataset.size());
  simdjson::builder::string_builder sb{1024U};
  for (const auto &src : dataset) {
    sb.clear();
    sb.start_object();
    sb.append_key_value("id", src.id);
    sb.append_comma();
    sb.append_key_value("name", std::string_view{src.name});
    sb.append_comma();
    sb.append_key_value("category", std::string_view{src.category});
    sb.append_comma();
    sb.append_key_value("price", src.price);
    sb.append_comma();
    sb.append_key_value("quantity", src.quantity);
    sb.append_comma();
    sb.append_key_value("active", src.active);
    sb.append_comma();
    sb.append_key_value("tags", std::span<const std::string>{src.tags});
    sb.append_comma();
    sb.append_key_value("rating", src.rating_value);
    sb.append_comma();
    sb.append_key_value("total", std::int64_t{0});
    sb.end_object();
    std::string_view full;
    if (sb.view().get(full) == simdjson::SUCCESS && full.size() >= 2U) {
      // Strip trailing "0}" so request path only appends "<total>}"
      full.remove_suffix(2U);
      out.push_back(
          {.pre_total = std::string{full},
           .price_x_qty = src.price * src.quantity});
    }
  }
  return out;
}

void json_response(http::request_context &request,
                   const std::vector<arena::item> &dataset,
                   bool allow_compress = false) {
  static const auto prepared = prepare_json_items(dataset);
  const auto requested = parse_integer(request.param("count"));
  if (requested < 1 ||
      requested > static_cast<std::int64_t>(prepared.size())) {
    request.text(http::status::bad_request, "invalid item count");
    return;
  }

  const auto multiplier = query_integer(request.query_string(), "m", 1);
  const auto count = static_cast<std::size_t>(requested);

  thread_local std::string json_buf;
  json_buf.clear();
  if (json_buf.capacity() < 16384U)
    json_buf.reserve(16384U);

  json_buf.append("{\"items\":[", 10U);
  char num_buf[32];
  for (std::size_t index = 0; index < count; ++index) {
    if (index != 0)
      json_buf.push_back(',');
    const auto &item = prepared[index];
    json_buf.append(item.pre_total.data(), item.pre_total.size());
    const auto total = item.price_x_qty * multiplier;
    const auto [end, _] = std::to_chars(num_buf, num_buf + sizeof(num_buf), total);
    json_buf.append(num_buf, static_cast<std::size_t>(end - num_buf));
    json_buf.push_back('}');
  }
  json_buf.append("],\"count\":", 10U);
  {
    const auto [end, _] = std::to_chars(num_buf, num_buf + sizeof(num_buf), count);
    json_buf.append(num_buf, static_cast<std::size_t>(end - num_buf));
  }
  json_buf.push_back('}');
  const std::string_view payload{json_buf};

  request.resp()
      .set_status(http::status::ok)
      .set_header("Content-Type", "application/json");
  if (allow_compress) {
    const auto ae = request.get_header("accept-encoding");
    if (accepts_encoding(ae, "gzip")) {
      bool compressed = false;
      request.resp().generate_body([&](std::string &out) {
        compressed = compress_gzip_fast(payload, out, 1);
        return std::expected<void, std::error_code>{};
      });
      if (compressed) {
        request.resp()
            .set_header("Content-Encoding", "gzip")
            .set_header("Vary", "Accept-Encoding");
        return;
      }
    } else if (accepts_encoding(ae, "br")) {
      bool compressed = false;
      request.resp().generate_body([&](std::string &out) {
        compressed = compress_brotli_fast(payload, out, 1);
        return std::expected<void, std::error_code>{};
      });
      if (compressed) {
        request.resp()
            .set_header("Content-Encoding", "br")
            .set_header("Vary", "Accept-Encoding");
        return;
      }
    }
  }
  request.resp().set_body(payload);
}

void write_reordered_json(simdjson::dom::element element, std::uint64_t k,
                          simdjson::builder::string_builder &out) {
  switch (element.type()) {
  case simdjson::dom::element_type::ARRAY: {
    simdjson::dom::array arr{};
    if (element.get_array().get(arr))
      return;
    std::vector<simdjson::dom::element> items;
    items.reserve(arr.size());
    for (auto child : arr)
      items.push_back(child);
    if (items.size() >= 2U) {
      std::reverse(items.begin(), items.end());
      const auto shift = static_cast<std::size_t>(k % items.size());
      if (shift > 0U)
        std::rotate(items.begin(), items.end() - static_cast<std::ptrdiff_t>(shift),
                    items.end());
    }
    out.start_array();
    bool first = true;
    for (const auto &child : items) {
      if (!first)
        out.append_comma();
      first = false;
      write_reordered_json(child, k, out);
    }
    out.end_array();
    break;
  }
  case simdjson::dom::element_type::OBJECT: {
    simdjson::dom::object obj{};
    if (element.get_object().get(obj))
      return;
    out.start_object();
    bool first = true;
    for (const auto &field : obj) {
      if (!first)
        out.append_comma();
      first = false;
      out.escape_and_append_with_quotes(field.key);
      out.append_colon();
      write_reordered_json(field.value, k, out);
    }
    out.end_object();
    break;
  }
  case simdjson::dom::element_type::INT64: {
    std::int64_t val{};
    if (!element.get_int64().get(val))
      out.append(val);
    break;
  }
  case simdjson::dom::element_type::UINT64: {
    std::uint64_t val{};
    if (!element.get_uint64().get(val))
      out.append(val);
    break;
  }
  case simdjson::dom::element_type::DOUBLE: {
    double val{};
    if (!element.get_double().get(val))
      out.append(val);
    break;
  }
  case simdjson::dom::element_type::STRING: {
    std::string_view val{};
    if (!element.get_string().get(val))
      out.escape_and_append_with_quotes(val);
    break;
  }
  case simdjson::dom::element_type::BOOL: {
    bool val{};
    if (!element.get_bool().get(val))
      out.append(val);
    break;
  }
  case simdjson::dom::element_type::NULL_VALUE:
    out.append_null();
    break;
  default:
    break;
  }
}

void json_roundtrip(http::request_context &request) {
  const auto body = request.body();
  if (body.empty() || body.size() > 1024U * 1024U) {
    request.text(http::status::bad_request, "invalid json body");
    return;
  }

  const auto k_signed = query_integer(request.query_string(), "k", 0);
  if (k_signed < 0) {
    request.text(http::status::bad_request, "invalid k");
    return;
  }
  const auto k = static_cast<std::uint64_t>(k_signed);

  thread_local simdjson::dom::parser parser;
  thread_local std::string padded_buf;
  padded_buf.resize(body.size() + simdjson::SIMDJSON_PADDING);
  std::memcpy(padded_buf.data(), body.data(), body.size());
  std::memset(padded_buf.data() + body.size(), 0, simdjson::SIMDJSON_PADDING);

  simdjson::dom::element root{};
  const auto parse_err =
      parser.parse(padded_buf.data(), body.size(), false).get(root);
  if (parse_err != simdjson::SUCCESS ||
      (root.type() != simdjson::dom::element_type::OBJECT &&
       root.type() != simdjson::dom::element_type::ARRAY)) {
    request.text(http::status::bad_request, "invalid json");
    return;
  }

  thread_local simdjson::builder::string_builder out{65536U};
  out.clear();
  write_reordered_json(root, k, out);
  std::string_view payload;
  if (out.view().get(payload)) {
    request.text(http::status::internal_server_error, "serialization failed");
    return;
  }
  request.resp()
      .set_status(http::status::ok)
      .set_header("Content-Type", "application/json")
      .set_body(payload);
}

auto get_sum(std::span<const std::byte> payload)
    -> std::expected<grpc::byte_buffer, grpc::status> {
  std::uint32_t left{}, right{};
  auto decoded = grpc::proto::visit_message(
      payload, [&](const grpc::proto::field_view &field) {
        if (field.type != grpc::proto::wire_type::varint)
          return;
        if (field.number == 1)
          left = static_cast<std::uint32_t>(field.varint_value);
        else if (field.number == 2)
          right = static_cast<std::uint32_t>(field.varint_value);
      });
  if (!decoded)
    return std::unexpected(grpc::make_status(
        grpc::status_code::invalid_argument, "invalid SumRequest"));

  grpc::byte_buffer response;
  const auto result = std::bit_cast<std::int32_t>(left + right);
  if (result != 0)
    grpc::proto::append_int64(response, 1, result);
  return response;
}

auto echo(ws::ws_context &connection) -> cn::task<void> {
  (void)co_await connection.raw_connection().async_process_messages(
      [](ws::opcode op, std::span<const std::byte> payload,
         ws::message_writer &output) -> std::expected<void, std::error_code> {
        return output.send(op, payload);
      });
}

auto make_router(grpc::service_router &grpc_service, bool websocket,
                 const std::vector<arena::item> &dataset,
                 postgres_shards &database, redis_cache &cache)
    -> http::router {
  auto static_cache = std::make_shared<static_file_cache>("/data/static");
  http::router routes;
  routes.get_sync("/static/*filepath",
                  [static_cache](http::request_context &request) {
                    static_cache->serve(request);
                  });
  routes.get_sync("/baseline11", baseline);
  routes.post_sync("/baseline11", baseline);
  routes.get_sync("/baseline2", baseline);
  routes.get_sync("/pipeline", [](http::request_context &request) {
    request.text(http::status::ok, "ok");
  });
  routes.get("/delay/:ms",
             [](http::request_context &request) -> cn::task<void> {
               const auto delay = parse_integer(request.param("ms"));
               if (delay < 0 || delay > 60'000) {
                 request.text(http::status::bad_request, "invalid delay");
                 co_return;
               }
               if (delay > 0) {
                 (void)co_await cn::async_timer_wait(
                     request.io_ctx(), std::chrono::milliseconds{delay});
               }
               respond_integer(request, delay);
             });

  routes.get_sync("/json/:count",
                  [&dataset](http::request_context &request) {
                    json_response(request, dataset, true);
                  });
  routes.get_sync("/public/baseline", baseline);
  routes.get_sync("/public/json/:count",
                  [&dataset](http::request_context &request) {
                    json_response(request, dataset, false);
                  });

  routes.post_sync("/echo", [](http::request_context &request) {
    request.resp()
        .set_status(http::status::ok)
        .set_header("Content-Type", "application/octet-stream")
        .set_body(request.body());
  });
  routes.post_sync("/json", json_roundtrip);
  routes.get("/async-db",
             [&database](http::request_context &request) -> cn::task<void> {
               co_await async_database(request, database);
             });
  routes.get("/fortunes",
             [&database](http::request_context &request) -> cn::task<void> {
               co_await fortunes_handler(request, database);
             });
  routes.get(
      "/api/items/:id",
      [&database, &cache](http::request_context &request) -> cn::task<void> {
        co_await api_item_get(request, database, cache);
      });
  routes.post(
      "/api/items/:id",
      [&database, &cache](http::request_context &request) -> cn::task<void> {
        co_await api_item_update(request, database, cache);
      });
  routes.get(
      "/api/me",
      [&database, &cache](http::request_context &request) -> cn::task<void> {
        co_await api_me(request, database, cache);
      });
  routes.any_sync("/benchmark.BenchmarkService/GetSum",
                  grpc_service.make_http_sync_handler());
  if (websocket) {
    routes.get("/ws", [](http::request_context &request) -> cn::task<void> {
      auto accepted = ws::accept_upgrade(request, echo);
      if (!accepted)
        request.text(http::status::bad_request, "Bad WebSocket handshake");
      co_return;
    });
  }
  return routes;
}

void configure_server(http::server &server, grpc::service_router &service,
                      bool websocket, const std::vector<arena::item> &dataset,
                      postgres_shards &database, redis_cache &cache) {
  server.set_response_header_options(
      {.emit_server = false, .emit_date = false});
  server.set_router(make_router(service, websocket, dataset, database, cache));
  server.set_h2_sync_adapter(service.make_h2_sync_handler(),
                             service.make_h2_request_filter());
}

[[nodiscard]] auto available_processors() -> std::vector<unsigned> {
  std::vector<unsigned> eligible;
#ifdef __linux__
  cpu_set_t affinity;
  CPU_ZERO(&affinity);
  if (::sched_getaffinity(0, sizeof(affinity), &affinity) == 0) {
    for (unsigned processor = 0; processor < CPU_SETSIZE; ++processor)
      if (CPU_ISSET(processor, &affinity))
        eligible.push_back(processor);
  }
#endif
  if (eligible.empty()) {
    const auto count = std::max(std::thread::hardware_concurrency(), 1U);
    eligible.resize(count);
    std::iota(eligible.begin(), eligible.end(), 0U);
  }

#ifdef __linux__
  auto read_topology_id =
      [](unsigned processor,
         std::string_view field) -> std::optional<unsigned> {
    std::ifstream input{std::format("/sys/devices/system/cpu/cpu{}/topology/{}",
                                    processor, field)};
    unsigned value{};
    if (input >> value)
      return value;
    return std::nullopt;
  };

  std::set<std::pair<unsigned, unsigned>> physical_cores;
  std::vector<unsigned> primary_threads;
  std::vector<unsigned> sibling_threads;
  primary_threads.reserve(eligible.size());
  sibling_threads.reserve(eligible.size());
  for (const auto processor : eligible) {
    const auto package = read_topology_id(processor, "physical_package_id");
    const auto core = read_topology_id(processor, "core_id");
    if (!package || !core || physical_cores.emplace(*package, *core).second)
      primary_threads.push_back(processor);
    else
      sibling_threads.push_back(processor);
  }

  // One worker per assigned logical CPU. The benchmark gives the server both
  // SMT threads of each core, and the I/O-bound workers scale across them.
  // Primary threads come first so a smaller CNETMOD_HTTP_WORKERS keeps one
  // worker per physical core before doubling up on a sibling.
  primary_threads.insert(primary_threads.end(), sibling_threads.begin(),
                         sibling_threads.end());
  if (const auto *configured = std::getenv("CNETMOD_HTTP_WORKERS")) {
    unsigned requested{};
    const auto text = std::string_view{configured};
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), requested);
    if (error == std::errc{} && end == text.data() + text.size() &&
        requested > 0 && requested <= eligible.size())
      primary_threads.resize(requested);
  }

  if (!primary_threads.empty())
    return primary_threads;
#endif
  return eligible;
}

auto listen(http::server &server, std::uint16_t port) -> bool {
  auto result = server.listen("0.0.0.0", port,
                              {.reuse_address = true, .no_delay = true}, 4096);
  if (!result)
    logger::error{"listen {} failed: {}", port, result.error().message()};
  return result.has_value();
}

[[nodiscard]] auto environment_port(const char *name,
                                    std::uint16_t fallback) noexcept
    -> std::uint16_t {
  const auto *configured = std::getenv(name);
  if (configured == nullptr)
    return fallback;
  const auto text = std::string_view{configured};
  unsigned value{};
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value == 0 ||
      value > std::numeric_limits<std::uint16_t>::max())
    return fallback;
  return static_cast<std::uint16_t>(value);
}

std::atomic<bool> g_shutdown_requested{false};

void handle_shutdown_signal(int) noexcept {
  g_shutdown_requested.store(true, std::memory_order_relaxed);
}

} // namespace

auto main() -> int {
  std::signal(SIGINT, handle_shutdown_signal);
  std::signal(SIGTERM, handle_shutdown_signal);
  cn::net_init network;
  logger::init("cnetmod-httparena", logger::level::warn);

  auto processors = available_processors();
  cn::server_context runtime{
      static_cast<unsigned>(processors.size()),
      1U,
      {.enabled = true, .worker_processors = std::move(processors)},
      cn::io_context_options{.queue_depth = 4096U}};
  postgres_shards database{runtime};
  redis_cache cache{runtime};

  grpc::service_router grpc_service;
  grpc_service.add_unary_sync("benchmark.BenchmarkService", "GetSum", get_sum);

  auto dataset = load_dataset();
  if (!dataset || dataset->size() != 50U) {
    logger::error{"failed to load the HttpArena JSON dataset"};
    logger::shutdown();
    return 2;
  }

  http::server public_server{runtime};
  http::server h2c_server{runtime};
  http::server h1_tls_server{runtime};
  http::server h2_tls_server{runtime};
  std::unique_ptr<http::server> probe_server;
  configure_server(public_server, grpc_service, true, *dataset, database,
                   cache);
  configure_server(h2c_server, grpc_service, false, *dataset, database, cache);
  configure_server(h1_tls_server, grpc_service, false, *dataset, database,
                   cache);
  configure_server(h2_tls_server, grpc_service, false, *dataset, database,
                   cache);

  const auto public_port = environment_port("H1_PORT", 8080);
  const auto h2c_port = environment_port("H2C_PORT", 8082);
  const auto probe_port = environment_port("H1_PROBE_PORT", public_port);
  const auto has_certificates =
      std::filesystem::is_regular_file("/certs/server.crt") &&
      std::filesystem::is_regular_file("/certs/server.key");

  std::optional<cn::ssl_context> h1_tls;
  std::optional<cn::ssl_context> h2_tls;
  if (has_certificates) {
    auto h1_result = cn::ssl_context::server();
    auto h2_result = cn::ssl_context::server();
    if (!h1_result || !h2_result) {
      logger::error{"failed to create HttpArena TLS context"};
      logger::shutdown();
      return 2;
    }
    h1_tls.emplace(std::move(*h1_result));
    h2_tls.emplace(std::move(*h2_result));
    if (!h1_tls->load_cert_file("/certs/server.crt") ||
        !h1_tls->load_key_file("/certs/server.key") ||
        !h2_tls->load_cert_file("/certs/server.crt") ||
        !h2_tls->load_key_file("/certs/server.key")) {
      logger::error{"failed to load HttpArena TLS certificate"};
      logger::shutdown();
      return 2;
    }
    h1_tls->configure_alpn_server({"http/1.1"});
    h2_tls->configure_alpn_server({"h2"});
    h1_tls_server.set_ssl_context(*h1_tls);
    h2_tls_server.set_ssl_context(*h2_tls);
  }

  if (!listen(public_server, public_port) || !listen(h2c_server, h2c_port) ||
      (has_certificates &&
       (!listen(h1_tls_server, 8081) || !listen(h2_tls_server, 8443)))) {
    logger::shutdown();
    return 3;
  }

  if (probe_port != public_port) {
    probe_server = std::make_unique<http::server>(runtime);
    configure_server(*probe_server, grpc_service, false, *dataset, database,
                     cache);
    if (!listen(*probe_server, probe_port))
      probe_server.reset();
  }

  cn::spawn(runtime.accept_io(), public_server.run());
  cn::spawn(runtime.accept_io(), h2c_server.run());
  if (has_certificates) {
    cn::spawn(runtime.accept_io(), h1_tls_server.run());
    cn::spawn(runtime.accept_io(), h2_tls_server.run());
  }
  if (probe_server)
    cn::spawn(runtime.accept_io(), probe_server->run());
  if (cache.enabled())
    cache.start();
  std::jthread shutdown_watcher([&runtime](std::stop_token token) {
    while (!token.stop_requested()) {
      if (g_shutdown_requested.load(std::memory_order_relaxed)) {
        runtime.stop();
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
  });
  runtime.run();
  shutdown_watcher.request_stop();
  logger::shutdown();
  return 0;
}
