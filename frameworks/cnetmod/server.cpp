#include <cnetmod/config.hpp>
#include <cnetmod/json.hpp>
#include <simdjson.h>
#include <csignal>
#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif
#ifdef __linux__
#include <sched.h>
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
import cnetmod.protocol.http.static_files;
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
  if (text.empty())
    return 0;
  const char *p = text.data();
  const char *const end = p + text.size();
  bool neg = false;
  if (*p == '-') {
    neg = true;
    ++p;
    if (p == end)
      return 0;
  }
  const std::uint64_t limit =
      neg ? (static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1ULL)
          : static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  std::uint64_t acc = 0;
  while (p < end) {
    const unsigned d = static_cast<unsigned char>(*p - '0');
    if (d > 9U || acc > (limit - d) / 10U)
      return 0;
    acc = acc * 10U + d;
    ++p;
  }
  return neg ? static_cast<std::int64_t>(0ULL - acc)
             : static_cast<std::int64_t>(acc);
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
      options.minimum_connections = per_worker;
      options.maximum_connections = per_worker;
      options.max_pipeline_batch = 16U;
      options.acquire_timeout = std::chrono::milliseconds{5000};
      shards_.push_back({worker, std::make_unique<pg::connection_pool>(
                                     *worker, std::move(options))});
    }
  }

  [[nodiscard]] auto for_context(cn::io_context &context) noexcept
      -> pg::connection_pool * {
    thread_local const postgres_shards *cached_owner = nullptr;
    thread_local cn::io_context *cached_ctx = nullptr;
    thread_local pg::connection_pool *cached_pool = nullptr;
    if (cached_owner == this && cached_ctx == &context)
      return cached_pool;
    for (auto &shard : shards_) {
      if (shard.context == &context) {
        cached_owner = this;
        cached_ctx = &context;
        cached_pool = shard.pool.get();
        return cached_pool;
      }
    }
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

struct pooled_string_arena {
  std::string buf;

  explicit pooled_string_arena(std::size_t initial_cap = 32768U) {
    auto &pool = free_list();
    if (!pool.empty()) {
      buf = std::move(pool.back());
      pool.pop_back();
      buf.clear();
    } else {
      buf.reserve(initial_cap);
    }
  }

  ~pooled_string_arena() {
    auto &pool = free_list();
    if (pool.size() < 64U && buf.capacity() <= 262144U) {
      buf.clear();
      pool.push_back(std::move(buf));
    }
  }

  pooled_string_arena(const pooled_string_arena &) = delete;
  auto operator=(const pooled_string_arena &) -> pooled_string_arena & = delete;

  struct span_ref {
    std::uint32_t offset{};
    std::uint32_t length{};
  };

  auto append(std::string_view sv) -> span_ref {
    const auto off = static_cast<std::uint32_t>(buf.size());
    buf.append(sv.data(), sv.size());
    return {off, static_cast<std::uint32_t>(sv.size())};
  }

  [[nodiscard]] auto view(span_ref ref) const noexcept -> std::string_view {
    return std::string_view{buf.data() + ref.offset, ref.length};
  }

private:
  static auto free_list() -> std::vector<std::string> & {
    thread_local std::vector<std::string> list;
    return list;
  }
};

inline void append_int64(std::string &out, std::int64_t value) {
  char buf[32];
  const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), value);
  if (ec == std::errc{})
    out.append(buf, static_cast<std::size_t>(end - buf));
}

inline void append_json_escaped(std::string &out, std::string_view text) {
  out.push_back('"');
  const char *p = text.data();
  const std::size_t n = text.size();
  std::size_t start = 0;
  std::size_t i = 0;
#if defined(__SSE2__)
  const __m128i v_quote = _mm_set1_epi8('"');
  const __m128i v_bslash = _mm_set1_epi8('\\');
  const __m128i v_ctrl = _mm_set1_epi8(0x1f);
  const __m128i v_neg1 = _mm_set1_epi8(-1);
#endif
  while (i < n) {
#if defined(__SSE2__)
    while (i + 16U <= n) {
      const __m128i chunk =
          _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
      const __m128i eq_q = _mm_cmpeq_epi8(chunk, v_quote);
      const __m128i eq_b = _mm_cmpeq_epi8(chunk, v_bslash);
      // Unsigned <= 0x1f: signed (chunk >= 0 && chunk <= 0x1f)
      const __m128i le_ctrl = _mm_andnot_si128(
          _mm_cmpgt_epi8(chunk, v_ctrl), _mm_cmpgt_epi8(chunk, v_neg1));
      const int mask =
          _mm_movemask_epi8(_mm_or_si128(_mm_or_si128(eq_q, eq_b), le_ctrl));
      if (mask != 0) {
        i += static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(mask)));
        break;
      }
      i += 16U;
    }
    if (i >= n)
      break;
#endif
    const auto c = static_cast<unsigned char>(p[i]);
    if (c >= 0x20U && c != '"' && c != '\\') {
      ++i;
      continue;
    }
    if (i > start)
      out.append(p + start, i - start);
    switch (c) {
    case '"':
      out.append("\\\"", 2U);
      break;
    case '\\':
      out.append("\\\\", 2U);
      break;
    case '\b':
      out.append("\\b", 2U);
      break;
    case '\f':
      out.append("\\f", 2U);
      break;
    case '\n':
      out.append("\\n", 2U);
      break;
    case '\r':
      out.append("\\r", 2U);
      break;
    case '\t':
      out.append("\\t", 2U);
      break;
    default: {
      constexpr char hex[] = "0123456789abcdef";
      char esc[6] = {'\\', 'u', '0', '0', hex[(c >> 4U) & 0xFU], hex[c & 0xFU]};
      out.append(esc, 6U);
      break;
    }
    }
    ++i;
    start = i;
  }
  if (start < n)
    out.append(p + start, n - start);
  out.push_back('"');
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

  struct raw_item {
    std::int64_t id{};
    pooled_string_arena::span_ref name{};
    pooled_string_arena::span_ref category{};
    std::int64_t price{};
    std::int64_t quantity{};
    bool active{};
    pooled_string_arena::span_ref tags{};
    std::int64_t score{};
    std::int64_t rating_count{};
  };

  pooled_string_arena arena{16384U};
  std::array<raw_item, 50> raw_items{};
  std::size_t count = 0;

  auto on_row = [&](pg::raw_row_view row) {
    if (row.size() != 9U || count == raw_items.size())
      return;
    raw_items[count++] = {
        .id = row[0] ? parse_integer(*row[0]) : 0,
        .name = row[1] ? arena.append(*row[1]) : pooled_string_arena::span_ref{},
        .category =
            row[2] ? arena.append(*row[2]) : pooled_string_arena::span_ref{},
        .price = row[3] ? parse_integer(*row[3]) : 0,
        .quantity = row[4] ? parse_integer(*row[4]) : 0,
        .active = row[5] && (*row[5] == "t" || *row[5] == "1"),
        .tags = row[6] ? arena.append(*row[6]) : pooled_string_arena::span_ref{},
        .score = row[7] ? parse_integer(*row[7]) : 0,
        .rating_count = row[8] ? parse_integer(*row[8]) : 0};
  };

  auto result = co_await pool->execute_each(
      pg::with_params(
          "SELECT id, name, category, price, quantity, active, tags, "
          "rating_score, rating_count FROM items "
          "WHERE price BETWEEN $1 AND $2 LIMIT $3",
          {pg::param_value::from_int(minimum),
           pg::param_value::from_int(maximum),
           pg::param_value::from_int(limit)}),
      on_row);
  if (result.is_err()) {
    request.text(http::status::service_unavailable, "database query failed");
    co_return;
  }

  request.resp()
      .set_status(http::status::ok)
      .set_content_type("application/json; charset=utf-8");
  (void)request.resp().generate_body(
      [&](std::string &out) -> std::expected<void, std::error_code> {
        out.reserve(count * 192U + 64U);
        out.append("{\"items\":[", 10U);
        for (std::size_t i = 0; i < count; ++i) {
          if (i != 0U)
            out.push_back(',');
          const auto &r = raw_items[i];
          out.append("{\"id\":", 6U);
          append_int64(out, r.id);
          out.append(",\"name\":", 8U);
          append_json_escaped(out, arena.view(r.name));
          out.append(",\"category\":", 12U);
          append_json_escaped(out, arena.view(r.category));
          out.append(",\"price\":", 9U);
          append_int64(out, r.price);
          out.append(",\"quantity\":", 12U);
          append_int64(out, r.quantity);
          out.append(r.active ? ",\"active\":true,\"tags\":"
                              : ",\"active\":false,\"tags\":");
          const auto tags_sv = arena.view(r.tags);
          out.append(tags_sv.empty() ? std::string_view{"[]"} : tags_sv);
          out.append(",\"rating\":{\"score\":", 20U);
          append_int64(out, r.score);
          out.append(",\"count\":", 9U);
          append_int64(out, r.rating_count);
          out.append("}}", 2U);
        }
        out.append("],\"count\":", 10U);
        append_int64(out, static_cast<std::int64_t>(count));
        out.push_back('}');
        return {};
      });
}

void append_html_escaped(std::string &out, std::string_view text) {
  const char *p = text.data();
  const std::size_t n = text.size();
  std::size_t start = 0;
  std::size_t i = 0;
#if defined(__SSE2__)
  const __m128i v_amp = _mm_set1_epi8('&');
  const __m128i v_lt = _mm_set1_epi8('<');
  const __m128i v_gt = _mm_set1_epi8('>');
  const __m128i v_quot = _mm_set1_epi8('"');
  const __m128i v_apos = _mm_set1_epi8('\'');
#endif
  while (i < n) {
#if defined(__SSE2__)
    while (i + 16U <= n) {
      const __m128i chunk =
          _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
      const __m128i m1 =
          _mm_or_si128(_mm_cmpeq_epi8(chunk, v_amp), _mm_cmpeq_epi8(chunk, v_lt));
      const __m128i m2 =
          _mm_or_si128(_mm_cmpeq_epi8(chunk, v_gt), _mm_cmpeq_epi8(chunk, v_quot));
      const __m128i m3 = _mm_cmpeq_epi8(chunk, v_apos);
      const int mask = _mm_movemask_epi8(_mm_or_si128(_mm_or_si128(m1, m2), m3));
      if (mask != 0) {
        i += static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(mask)));
        break;
      }
      i += 16U;
    }
    if (i >= n)
      break;
#endif
    std::string_view replacement;
    switch (p[i]) {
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
      ++i;
      continue;
    }
    if (i > start)
      out.append(p + start, i - start);
    out.append(replacement);
    ++i;
    start = i;
  }
  if (start < n)
    out.append(p + start, n - start);
}

struct pooled_fortune_refs {
  using entry_t = std::pair<std::int64_t, pooled_string_arena::span_ref>;
  std::vector<entry_t> vec;

  pooled_fortune_refs() {
    auto &pool = free_list();
    if (!pool.empty()) {
      vec = std::move(pool.back());
      pool.pop_back();
      vec.clear();
    } else {
      vec.reserve(64U);
    }
  }

  ~pooled_fortune_refs() {
    auto &pool = free_list();
    if (pool.size() < 64U && vec.capacity() <= 1024U) {
      vec.clear();
      pool.push_back(std::move(vec));
    }
  }

  pooled_fortune_refs(const pooled_fortune_refs &) = delete;
  auto operator=(const pooled_fortune_refs &) -> pooled_fortune_refs & = delete;

private:
  static auto free_list() -> std::vector<std::vector<entry_t>> & {
    thread_local std::vector<std::vector<entry_t>> list;
    return list;
  }
};

[[nodiscard]] inline auto write_int64_raw(char *w, std::int64_t value) noexcept
    -> char * {
  const auto [end, ec] = std::to_chars(w, w + 32, value);
  return ec == std::errc{} ? end : w;
}

[[nodiscard]] inline auto write_html_escaped_raw(char *w,
                                                 std::string_view text) noexcept
    -> char * {
  const char *p = text.data();
  const std::size_t n = text.size();
  std::size_t start = 0;
  std::size_t i = 0;
#if defined(__AVX2__)
  const __m256i v_amp256 = _mm256_set1_epi8('&');
  const __m256i v_lt256 = _mm256_set1_epi8('<');
  const __m256i v_gt256 = _mm256_set1_epi8('>');
  const __m256i v_quot256 = _mm256_set1_epi8('"');
  const __m256i v_apos256 = _mm256_set1_epi8('\'');
#endif
#if defined(__SSE2__)
  const __m128i v_amp = _mm_set1_epi8('&');
  const __m128i v_lt = _mm_set1_epi8('<');
  const __m128i v_gt = _mm_set1_epi8('>');
  const __m128i v_quot = _mm_set1_epi8('"');
  const __m128i v_apos = _mm_set1_epi8('\'');
#endif
  while (i < n) {
#if defined(__AVX2__)
    while (i + 32U <= n) {
      const __m256i chunk =
          _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
      const __m256i m1 = _mm256_or_si256(_mm256_cmpeq_epi8(chunk, v_amp256),
                                         _mm256_cmpeq_epi8(chunk, v_lt256));
      const __m256i m2 = _mm256_or_si256(_mm256_cmpeq_epi8(chunk, v_gt256),
                                         _mm256_cmpeq_epi8(chunk, v_quot256));
      const __m256i m3 = _mm256_cmpeq_epi8(chunk, v_apos256);
      const unsigned mask = static_cast<unsigned>(
          _mm256_movemask_epi8(_mm256_or_si256(_mm256_or_si256(m1, m2), m3)));
      if (mask != 0U) {
        i += static_cast<std::size_t>(std::countr_zero(mask));
        break;
      }
      i += 32U;
    }
    if (i >= n)
      break;
#endif
#if defined(__SSE2__)
    while (i + 16U <= n) {
      const __m128i chunk =
          _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
      const __m128i m1 =
          _mm_or_si128(_mm_cmpeq_epi8(chunk, v_amp), _mm_cmpeq_epi8(chunk, v_lt));
      const __m128i m2 =
          _mm_or_si128(_mm_cmpeq_epi8(chunk, v_gt), _mm_cmpeq_epi8(chunk, v_quot));
      const __m128i m3 = _mm_cmpeq_epi8(chunk, v_apos);
      const unsigned mask = static_cast<unsigned>(
          _mm_movemask_epi8(_mm_or_si128(_mm_or_si128(m1, m2), m3)));
      if (mask != 0U) {
        i += static_cast<std::size_t>(std::countr_zero(mask));
        break;
      }
      i += 16U;
    }
    if (i >= n)
      break;
#endif
    const char *rep = nullptr;
    std::size_t rep_len = 0;
    switch (p[i]) {
    case '&':
      rep = "&amp;";
      rep_len = 5U;
      break;
    case '<':
      rep = "&lt;";
      rep_len = 4U;
      break;
    case '>':
      rep = "&gt;";
      rep_len = 4U;
      break;
    case '"':
      rep = "&quot;";
      rep_len = 6U;
      break;
    case '\'':
      rep = "&#x27;";
      rep_len = 6U;
      break;
    default:
      ++i;
      continue;
    }
    if (i > start) {
      std::memcpy(w, p + start, i - start);
      w += (i - start);
    }
    std::memcpy(w, rep, rep_len);
    w += rep_len;
    ++i;
    start = i;
  }
  if (start < n) {
    std::memcpy(w, p + start, n - start);
    w += (n - start);
  }
  return w;
}

auto fortunes_handler(http::request_context &request, postgres_shards &database)
    -> cn::task<void> {
  auto *pool = database.for_context(request.io_ctx());
  if (pool == nullptr) {
    request.text(http::status::service_unavailable, "database unavailable");
    co_return;
  }

  pooled_string_arena arena{8192U};
  pooled_fortune_refs refs_guard;
  auto &refs = refs_guard.vec;
  std::size_t total_msg_bytes = 0U;

  auto on_row = [&](pg::raw_row_view row) {
    if (row.size() < 2U || !row[0] || !row[1])
      return;
    total_msg_bytes += row[1]->size();
    refs.emplace_back(parse_integer(*row[0]), arena.append(*row[1]));
  };

  auto result =
      co_await pool->execute_each("SELECT id, message FROM fortune", on_row);
  if (result.is_err()) {
    request.text(http::status::internal_server_error, "database query failed");
    co_return;
  }

  constexpr std::string_view extra_msg =
      "Additional fortune added at request time.";
  total_msg_bytes += extra_msg.size();
  refs.emplace_back(0, arena.append(extra_msg));

  std::ranges::sort(refs, [&](const auto &lhs, const auto &rhs) noexcept {
    return arena.view(lhs.second) < arena.view(rhs.second);
  });

  request.resp()
      .set_status(http::status::ok)
      .set_content_type("text/html; charset=utf-8");
  (void)request.resp().generate_body(
      [&](std::string &html) -> std::expected<void, std::error_code> {
        constexpr std::string_view kPrefix =
            "<!DOCTYPE html><html><head><title>Fortunes</title></head>"
            "<body><table><tr><th>id</th><th>message</th></tr>";
        constexpr std::string_view kSuffix = "</table></body></html>";
        const std::size_t max_bytes =
            kPrefix.size() + kSuffix.size() + refs.size() * 64U +
            total_msg_bytes * 6U;
        html.resize_and_overwrite(
            max_bytes, [&](char *dst, std::size_t) noexcept -> std::size_t {
              char *w = dst;
              std::memcpy(w, kPrefix.data(), kPrefix.size());
              w += kPrefix.size();
              for (const auto &[id, ref] : refs) {
                std::memcpy(w, "<tr><td>", 8U);
                w += 8U;
                w = write_int64_raw(w, id);
                std::memcpy(w, "</td><td>", 9U);
                w += 9U;
                w = write_html_escaped_raw(w, arena.view(ref));
                std::memcpy(w, "</td></tr>", 10U);
                w += 10U;
              }
              std::memcpy(w, kSuffix.data(), kSuffix.size());
              w += kSuffix.size();
              return static_cast<std::size_t>(w - dst);
            });
        return {};
      });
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
  if (pool == nullptr) {
    request.text(http::status::service_unavailable, "database unavailable");
    co_return;
  }
  auto lease = co_await pool->acquire();
  if (!lease) {
    request.text(http::status::service_unavailable, "database pool busy");
    co_return;
  }
  auto update_res = co_await lease->get().execute(pg::with_params(
      "UPDATE items SET name = $1, price = $2, quantity = $3 "
      "WHERE id = $4",
      {pg::param_value::from_string(std::move(input->name)),
       pg::param_value::from_int(input->price),
       pg::param_value::from_int(input->quantity),
       pg::param_value::from_int(id)}));
  if (update_res.is_err()) {
    request.text(http::status::internal_server_error, "database update failed");
    co_return;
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


void json_response(http::request_context &request,
                   const std::vector<arena::item> &dataset,
                   bool allow_compress = false) {
  const auto requested = parse_integer(request.param("count"));
  if (requested < 1 ||
      requested > static_cast<std::int64_t>(dataset.size())) {
    request.text(http::status::bad_request, "invalid item count");
    return;
  }

  const auto multiplier = query_integer(request.query_string(), "m", 1);
  const auto count = static_cast<std::size_t>(requested);

  thread_local simdjson::builder::string_builder sb{16384U};
  sb.clear();
  sb.start_object();
  sb.escape_and_append_with_quotes("items");
  sb.append_colon();
  sb.start_array();
  for (std::size_t index = 0; index < count; ++index) {
    if (index != 0U)
      sb.append_comma();
    const auto &src = dataset[index];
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
    sb.append_key_value("total", src.price * src.quantity * multiplier);
    sb.end_object();
  }
  sb.end_array();
  sb.append_comma();
  sb.append_key_value("count", static_cast<std::int64_t>(count));
  sb.end_object();

  std::string_view body;
  if (sb.view().get(body) != simdjson::SUCCESS) {
    request.text(http::status::internal_server_error,
                 "json serialization failed");
    return;
  }

  request.resp()
      .set_status(http::status::ok)
      .set_content_type("application/json");
  const bool want_compress =
      allow_compress && !request.get_header("Accept-Encoding").empty();
  if (want_compress) {
    static const cn::compress_options json_compress_opts{
        .min_size = 256U,
        .level = 1,
        .brotli_quality = 1,
        .prefer_gzip = false,
        .cache_capacity = 0U,
    };
    cn::set_compressed_body_sync(request, body, json_compress_opts);
  } else {
    request.resp().set_body(body);
  }
}

void write_reordered_dom_json(simdjson::dom::element element, std::uint64_t k,
                              simdjson::builder::string_builder &out,
                              std::vector<simdjson::dom::element> &scratch) {
  switch (element.type()) {
  case simdjson::dom::element_type::ARRAY: {
    simdjson::dom::array arr{};
    if (element.get_array().get(arr))
      return;
    const auto base = scratch.size();
    for (auto child : arr)
      scratch.push_back(child);
    const auto n = scratch.size() - base;
    out.start_array();
    if (n == 1U) {
      write_reordered_dom_json(scratch[base], k, out, scratch);
    } else if (n >= 2U) {
      const auto shift = static_cast<std::size_t>(k % n);
      std::size_t pos = shift == 0U ? (n - 1U) : (shift - 1U);
      for (std::size_t i = 0; i < n; ++i) {
        if (i != 0U)
          out.append_comma();
        write_reordered_dom_json(scratch[base + pos], k, out, scratch);
        pos = pos == 0U ? (n - 1U) : (pos - 1U);
      }
    }
    scratch.resize(base);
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
      write_reordered_dom_json(field.value, k, out, scratch);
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
  padded_buf.resize_and_overwrite(
      body.size() + simdjson::SIMDJSON_PADDING,
      [&](char *dst, std::size_t) noexcept {
        std::memcpy(dst, body.data(), body.size());
        std::memset(dst + body.size(), 0, simdjson::SIMDJSON_PADDING);
        return body.size() + simdjson::SIMDJSON_PADDING;
      });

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
  thread_local std::vector<simdjson::dom::element> array_scratch;
  out.clear();
  array_scratch.clear();
  write_reordered_dom_json(root, k, out, array_scratch);
  std::string_view payload;
  if (out.view().get(payload)) {
    request.text(http::status::internal_server_error, "serialization failed");
    return;
  }
  request.resp()
      .set_status(http::status::ok)
      .set_content_type("application/json")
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
  auto static_srv = std::make_shared<http::static_file_server>("/data/static");
  http::router routes;
  routes.get_sync("/static/*filepath",
                  [static_srv](http::request_context &request) {
                    static_srv->serve(request);
                  });
  routes.get_sync("/baseline11", baseline);
  routes.post_sync("/baseline11", baseline);
  routes.get_sync("/baseline2", [](http::request_context &request) {
    baseline(request);
    request.resp().set_omit_h2_content_length(true);
  });
  routes.get_sync("/pipeline", [](http::request_context &request) {
    request.text(http::status::ok, "ok");
  });
  routes.get_sync("/delay/:ms", [](http::request_context &request) {
    const auto delay = parse_integer(request.param("ms"));
    if (delay < 0 || delay > 60'000) {
      request.text(http::status::bad_request, "invalid delay");
      return;
    }
    respond_integer(request, delay);
    if (delay > 0) {
      request.resp().set_response_delay(std::chrono::milliseconds{delay});
    }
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
        .set_content_type("application/octet-stream")
        .set_borrowed_body(request.body(), {});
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
    routes.get_sync("/ws", [](http::request_context &request) {
      auto accepted = ws::accept_message_upgrade(
          request,
          [](ws::opcode op, std::span<const std::byte> payload,
             ws::message_writer &output) -> std::expected<void, std::error_code> {
            return output.send(op, payload);
          });
      if (!accepted)
        request.text(http::status::bad_request, "Bad WebSocket handshake");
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
      std::this_thread::sleep_for(std::chrono::milliseconds{200});
    }
  });
  runtime.run();
  shutdown_watcher.request_stop();
  logger::shutdown();
  return 0;
}
