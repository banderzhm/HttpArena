// Lightweight HTTP/3 PGO training client used only during Docker PGO-GENERATE.
// Exercises both baseline-h3 (short query-sum responses, high stream churn) and
// static-h3 (multi-packet precompressed static files) against local server-h3.
import std;
import cnetmod.core;
import cnetmod.core.log;
import cnetmod.core.ssl;
import cnetmod.coro.spawn;
import cnetmod.coro.task;
import cnetmod.coro.wait_group;
import cnetmod.io.io_context;
import cnetmod.protocol.http.semantics;
import cnetmod.protocol.http.v3.client;
import cnetmod.protocol.http.v3.session;

namespace {

auto send_one(cnetmod::http::v3::http3_client& client,
    const cnetmod::http::v3::http3_request& req,
    cnetmod::async_wait_group& wg) -> cnetmod::task<void>
{
    (void)co_await client.send_request(req);
    wg.done();
}

auto wait_and_stop(cnetmod::async_wait_group& done,
    cnetmod::io_context& ctx) -> cnetmod::task<void>
{
    co_await done.wait();
    ctx.stop();
}

auto run_connection(cnetmod::io_context& ctx, cnetmod::ssl_context& tls,
    std::uint16_t port, std::size_t baseline_rounds, std::size_t static_rounds,
    cnetmod::async_wait_group& done) -> cnetmod::task<void>
{
    cnetmod::http::v3::http3_client_options opts;
    opts.verify_certificate = false;
    opts.tls_sni_host = "localhost";
    opts.enable_path_mtu_discovery = true;
    opts.max_path_mtu = 1472;
    opts.h3_initial_max_data = 4 * 1024 * 1024;
    opts.h3_initial_max_stream_data = 1024 * 1024;

    cnetmod::http::v3::http3_client client{ctx, tls, opts};
    auto connected = co_await client.connect("127.0.0.1", port);
    if (!connected)
    {
        done.done();
        co_return;
    }

    auto make_req = [port](std::string_view path, std::string_view ae = {})
    {
        cnetmod::http::v3::http3_request req;
        req.method = cnetmod::http::http_method::GET;
        req.scheme = "https";
        req.host = "localhost";
        req.port = port;
        req.path = std::string{path};
        if (!ae.empty())
            req.headers.emplace("accept-encoding", std::string{ae});
        return req;
    };

    const std::array<cnetmod::http::v3::http3_request, 3> baseline_reqs{{
        make_req("/baseline2?a=1&b=2"),
        make_req("/baseline2?a=10&b=20&c=30"),
        make_req("/baseline2?a=7&b=8"),
    }};

    const std::array<cnetmod::http::v3::http3_request, 3> static_reqs{{
        make_req("/static/sample.txt", "br;q=1, gzip;q=0.8"),
        make_req("/static/sample.txt", "gzip"),
        make_req("/static/sample.txt"),
    }};

    // Run multiplexed batches so the server exercises concurrent stream
    // scheduling, batch packetization, ACK processing, and stream retirement.
    constexpr std::size_t kPipeline = 16;
    for (std::size_t base = 0; base < baseline_rounds; base += kPipeline)
    {
        const auto batch = std::min(kPipeline, baseline_rounds - base);
        cnetmod::async_wait_group wg;
        wg.add(batch);
        for (std::size_t i = 0; i < batch; ++i)
            cnetmod::spawn(ctx, send_one(client, baseline_reqs[(base + i) % baseline_reqs.size()], wg));
        co_await wg.wait();
    }
    for (std::size_t base = 0; base < static_rounds; base += kPipeline)
    {
        const auto batch = std::min(kPipeline, static_rounds - base);
        cnetmod::async_wait_group wg;
        wg.add(batch);
        for (std::size_t i = 0; i < batch; ++i)
            cnetmod::spawn(ctx, send_one(client, static_reqs[(base + i) % static_reqs.size()], wg));
        co_await wg.wait();
    }
    co_await client.close();
    done.done();
}

} // namespace

auto main(int argc, char** argv) -> int
{
    cnetmod::net_init network;
    logger::init("h3-pgo-client", logger::level::error);

    std::uint16_t port = 8443;
    std::size_t conns = 4;
    std::size_t baseline_rounds = 400;
    std::size_t static_rounds = 160;
    if (argc >= 2)
        port = static_cast<std::uint16_t>(std::strtoul(argv[1], nullptr, 10));
    if (argc >= 3)
        conns = std::strtoull(argv[2], nullptr, 10);
    if (argc >= 4)
        baseline_rounds = std::strtoull(argv[3], nullptr, 10);
    if (argc >= 5)
        static_rounds = std::strtoull(argv[4], nullptr, 10);

    auto tls = cnetmod::ssl_context::quic_client();
    if (!tls)
        return 1;
    tls->configure_alpn_client({"h3"});

    auto ctx = cnetmod::make_io_context();
    cnetmod::async_wait_group done;
    done.add(conns);
    for (std::size_t i = 0; i < conns; ++i)
        cnetmod::spawn(*ctx, run_connection(*ctx, *tls, port, baseline_rounds, static_rounds, done));

    cnetmod::spawn(*ctx, wait_and_stop(done, *ctx));
    ctx->run();
    logger::shutdown();
    return 0;
}
