// The web service with the real nginx and php-cgi (D6, D11, Q1): serving,
// sleeping when idle, waking under a burst of requests, Keep running, a bad
// project on its own, and nothing left running after stop().
//
// Needs nginx and php-cgi on this machine (Linux CI installs them; Windows
// runs the same flow against the CDN builds in CI's live step). Set
// FLOSERVER_TEST_NGINX / FLOSERVER_TEST_PHP_CGI to use other copies.

#ifndef _WIN32

#include "floserver/core/adminer.h"
#include "floserver/core/apache_settings.h"
#include "floserver/core/paths.h"
#include "floserver/core/phpmyadmin.h"
#include "floserver/core/process.h"
#include "floserver/core/project_registry.h"
#include "floserver/core/project_service.h"
#include "floserver/core/request_log.h"
#include "floserver/core/secret_store.h"
#include "floserver/core/shared_sites.h"
#include "floserver/core/trust_store.h"
#include "floserver/core/user_path.h"
#include "floserver/core/web_service.h"
#include "floserver/core/web_settings.h"
#include "test_util.h"

#include <doctest/doctest.h>

#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <thread>

using namespace floserver::core;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

std::optional<fs::path> tool(const char* env, const char* fallback) {
    const auto set = get_env(env);
    const fs::path p = set ? fs::path(*set) : fs::path(fallback);
    std::error_code ec;
    return fs::is_regular_file(p, ec) ? std::optional<fs::path>(p) : std::nullopt;
}

void fake_runtime(const fs::path& data, const std::string& name, const std::string& version, const std::string& variant) {
    const fs::path dir = runtimes_dir(data) / name / version;
    fs::create_directories(dir);
    test_util::write_file(dir / ".floserver-runtime.json",
                          nlohmann::json{{"schema", 1}, {"name", name}, {"version", version},
                                         {"platform", std::string(current_platform())}, {"variant", variant},
                                         {"license", "x"}, {"sha256", std::string(64, 'a')}}
                              .dump());
}

// GET (or `method` with `body`) over plain http; the whole reply, headers and all, or "" when it couldn't connect.
std::string get_raw(Port port, const std::string& host, const std::string& path = "/", const std::string& headers = "",
                    const std::string& method = "GET", const std::string& body = "") {
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    timeval tv{20, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
        close(s);
        return "";
    }
    std::string req = method + " " + path + " HTTP/1.0\r\nHost: " + host + "\r\n" + headers;  // no chunked replies
    if (!body.empty()) {
        req += "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n" + body;
    (void)send(s, req.data(), req.size(), 0);
    std::string resp;
    char buf[4096];  // NOLINT(modernize-avoid-c-arrays)
    for (ssize_t n = 0; (n = recv(s, buf, sizeof buf, 0)) > 0;) {
        resp.append(buf, static_cast<std::size_t>(n));
    }
    close(s);
    return resp;
}

// GET over plain http; "<status> <body>", or "" when it couldn't connect.
std::string get(Port port, const std::string& host, const std::string& path = "/") {
    const std::string resp = get_raw(port, host, path);
    const auto sp = resp.find(' ');
    const auto body = resp.find("\r\n\r\n");
    if (sp == std::string::npos || body == std::string::npos) {
        return "";
    }
    return resp.substr(sp + 1, 3) + " " + resp.substr(body + 4);
}

// This machine's nginx as an installed runtime.
void install_test_nginx(const fs::path& data, const fs::path& nginx) {
    fake_runtime(data, "nginx", "1.24.0", "");
    const fs::path nginx_dir = runtimes_dir(data) / "nginx" / "1.24.0";
    fs::create_directories(nginx_dir / "conf");
    fs::create_symlink(nginx, nginx_dir / "nginx");
    for (const char* f : {"mime.types", "fastcgi_params"}) {
        std::error_code ec;
        fs::copy_file(fs::path("/etc/nginx") / f, nginx_dir / "conf" / f, ec);
        if (ec) {
            test_util::write_file(nginx_dir / "conf" / f, std::string(f) == "mime.types" ? "types { text/html html; }\n"
                                  : "fastcgi_param QUERY_STRING $query_string;\nfastcgi_param REQUEST_METHOD $request_method;\n"
                                    "fastcgi_param CONTENT_TYPE $content_type;\nfastcgi_param CONTENT_LENGTH $content_length;\n"
                                    "fastcgi_param SCRIPT_NAME $fastcgi_script_name;\nfastcgi_param REQUEST_URI $request_uri;\n"
                                    "fastcgi_param SERVER_PROTOCOL $server_protocol;\nfastcgi_param REDIRECT_STATUS 200;\n");
        }
    }
}

// GET over https with curl, checking the certificate against FloServer's CA:
// the body, or "" when curl isn't here or it failed.
std::string curl_https(const fs::path& ca, const std::string& host, Port port, const std::string& path = "/") {
    const std::string url = "https://" + host + ":" + std::to_string(port) + path;
    const std::string cmd = "curl -s --max-time 20 --cacert '" + ca.string() + "' --resolve '" + host + ":" +
                            std::to_string(port) + ":127.0.0.1' '" + url + "' 2>/dev/null";
    FILE* pipe = popen(cmd.c_str(), "r");  // NOLINT(cert-env33-c): a test, with fixed arguments
    if (pipe == nullptr) {
        return "";
    }
    std::string out;
    std::array<char, 4096> buf{};
    for (std::size_t n = 0; (n = fread(buf.data(), 1, buf.size(), pipe)) > 0;) {
        out.append(buf.data(), n);
    }
    pclose(pipe);
    return out;
}

bool alive(std::uint32_t pid) { return ::kill(static_cast<pid_t>(pid), 0) == 0; }

template <class F>
bool eventually(F&& f, std::chrono::milliseconds limit = 10s) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
        if (f()) {
            return true;
        }
        std::this_thread::sleep_for(50ms);
    }
    return f();
}

}  // namespace

TEST_CASE("open connections to a port are seen") {
    std::string error;
    auto listener = LoopbackListener::open(0, error);  // any free port
    REQUIRE(listener);
    sockaddr_in addr{};
    socklen_t len = sizeof addr;
    REQUIRE(getsockname(static_cast<int>(listener->native()), reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const Port port = ntohs(addr.sin_port);
    CHECK_FALSE(has_open_connections(port));  // listening only
    const int c = socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(connect(c, reinterpret_cast<const sockaddr*>(&addr), len) == 0);
    CHECK(has_open_connections(port));  // waiting to be accepted counts
    close(c);
}

TEST_CASE("projects run with real nginx and php-cgi, sleep when idle and wake on a request") {
    const auto nginx = tool("FLOSERVER_TEST_NGINX", "/usr/sbin/nginx");
    const auto php = tool("FLOSERVER_TEST_PHP_CGI", "/usr/bin/php-cgi");
    if (!nginx || !php) {
        MESSAGE("nginx or php-cgi isn't installed here; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path data = tmp.path() / "data";
    install_test_nginx(data, *nginx);
    const fs::path nginx_dir = runtimes_dir(data) / "nginx" / "1.24.0";
    fake_runtime(data, "php", "8.3.6", "nts");
    fs::create_symlink(*php, runtimes_dir(data) / "php" / "8.3.6" / "php-cgi");

    const fs::path shop = tmp.path() / "shop";
    test_util::write_file(shop / "public" / "index.php", "<?php echo 'shop ', $_SERVER['REQUEST_URI'];");
    test_util::write_file(shop / "floserver.json", R"({"php": "8.3", "root": "public"})");
    const fs::path api = tmp.path() / "api";
    test_util::write_file(api / "index.php", "<?php echo 'api';");
    const fs::path broken = tmp.path() / "broken";
    test_util::write_file(broken / "floserver.json", R"({"php": 8})");
    const fs::path landing = tmp.path() / "landing";
    test_util::write_file(landing / "index.html", "landing page");

    AppConfig app;
    std::string error;
    REQUIRE(add_project(app, shop, "", error));
    REQUIRE(add_project(app, api, "", error));
    REQUIRE(add_project(app, broken, "", error));
    REQUIRE(add_project(app, landing, "", error));
    for (Project& p : app.projects) {
        p.on = true;
    }
    REQUIRE(save_app_config(app_config_file(data), app, error));

    // Ports nobody else here uses.
    const auto ports = pick_web_ports([](Port p) { return p > 1024 && can_listen_on_loopback(p); });
    REQUIRE(ports);
    CertStore certs(data);
    WebServiceConfig config;
    config.first_app_internal_port = test_util::app_port_base();
    config.data_dir = data;
    config.fixed_ports = WebPorts{static_cast<Port>(ports->http + 20000), static_cast<Port>(ports->https + 20000), true};
    config.idle_after = 2s;
    config.reload_every = 1s;
    WebService web(config, certs);
    web.start();
    const Port http = config.fixed_ports->http;

    auto st = web.status();
    INFO(st.dump(2));
    REQUIRE(st["nginx"]["running"] == true);
    const auto nginx_pid = st["nginx"]["pid"].get<std::uint32_t>();
    CHECK(st["sites"]["shop"]["address"] == "http://shop.localhost:" + std::to_string(http));
    CHECK(st["sites"]["shop"]["run"] == "sleeping");
    CHECK_FALSE(st["sites"].contains("broken"));  // a bad file only stops its own project
    CHECK(st["pools"].size() == 1);               // shop and api share PHP 8.3 with no extensions
    // HTML only: nginx serves it, with no PHP behind it.
    CHECK(st["sites"]["landing"]["run"] == "running");
    CHECK_FALSE(st["sites"]["landing"].contains("pool"));
    CHECK(get(http, "landing.localhost") == "200 landing page");

    SUBCASE("serve, sleep, wake under a burst") {
        CHECK(get(http, "shop.localhost", "/cart?x=1") == "200 shop /cart?x=1");
        CHECK(get(http, "api.localhost") == "200 api");
        CHECK(get(http, "other.localhost").starts_with("404 "));
        REQUIRE(eventually([&] { return web.status()["pools"][0]["state"] == "running"; }));
        const auto php_pid = web.status()["pools"][0]["pid"].get<std::uint32_t>();

        // Each project's requests go to its own log, for the window (step 5b).
        const auto shop_log = [&] { return read_request_log(request_log_file(web_dir(data), "shop"), 10); };
        REQUIRE(eventually([&] { return !shop_log().empty(); }));
        const auto logged = shop_log();
        CHECK(logged.back().method == "GET");
        CHECK(logged.back().uri == "/cart?x=1");
        CHECK(logged.back().status == 200);
        CHECK(read_request_log(request_log_file(web_dir(data), "api"), 10).size() == 1);

        // Every request to a running pool is answered, whichever worker takes
        // it (on Windows, php-cgi's own workers left 3 in 4 unanswered).
        CHECK(web.status()["pools"][0]["pids"].size() == 4);
        CHECK(web.status()["pools"][0]["ports"].size() == 4);
        int answered = 0;
        for (int i = 0; i < 20; ++i) {
            answered += get(http, "shop.localhost", "/n" + std::to_string(i)) == "200 shop /n" + std::to_string(i) ? 1 : 0;
        }
        CHECK(answered == 20);

        // A worker that ends is replaced; the others keep serving.
        ::kill(static_cast<pid_t>(php_pid), SIGKILL);
        CHECK(eventually([&] {
            const auto pids = web.status()["pools"][0]["pids"];
            return pids.size() == 4 && std::find(pids.begin(), pids.end(), php_pid) == pids.end();
        }, 5s));
        CHECK(get(http, "shop.localhost", "/after") == "200 shop /after");

        // No PHP request for the idle time: php-cgi is stopped, the port stays.
        REQUIRE(eventually([&] { return web.status()["pools"][0]["state"] == "sleeping"; }, 8s));
        CHECK(eventually([&] { return !alive(php_pid); }, 3s));

        // 30 requests at once while it wakes: every one is served.
        std::atomic<int> ok{0};
        std::vector<std::thread> threads;
        threads.reserve(30);
        for (int i = 0; i < 30; ++i) {
            threads.emplace_back([&] {
                if (get(http, "shop.localhost") == "200 shop /") {
                    ++ok;
                }
            });
        }
        for (auto& t : threads) {
            t.join();
        }
        CHECK(ok == 30);
    }

    SUBCASE("keep running holds php-cgi awake") {
        AppConfig changed = *load_app_config(app_config_file(data), error);
        find_project(changed, "api")->keep_running = true;
        REQUIRE(save_app_config(app_config_file(data), changed, error));
        st = web.reload();
        CHECK(st["pools"][0]["keep_running"] == true);
        REQUIRE(eventually([&] { return web.status()["pools"][0]["state"] == "running"; }, 3s));
        std::this_thread::sleep_for(3500ms);  // longer than the idle time
        CHECK(web.status()["pools"][0]["state"] == "running");
    }

    SUBCASE("a project turned off is no longer served; none on stops nginx") {
        AppConfig changed = *load_app_config(app_config_file(data), error);
        find_project(changed, "shop")->on = false;
        REQUIRE(save_app_config(app_config_file(data), changed, error));
        (void)web.reload();
        // reload() returns once nginx answers with the new config, but
        // nginx's old worker may still take a connection for a moment (seen
        // under ASan in CI): harmless for users, so the test waits briefly.
        CHECK(eventually([&] { return get(http, "shop.localhost").starts_with("404 "); }, 3s));
        CHECK(get(http, "api.localhost") == "200 api");
        // Turned on again: served again.
        find_project(changed, "shop")->on = true;
        REQUIRE(save_app_config(app_config_file(data), changed, error));
        (void)web.reload();
        CHECK(eventually([&] { return get(http, "shop.localhost") == "200 shop /"; }, 3s));
        for (Project& p : changed.projects) {
            p.on = false;
        }
        REQUIRE(save_app_config(app_config_file(data), changed, error));
        st = web.reload();
        CHECK(st["nginx"]["running"] == false);
        CHECK(eventually([&] { return !alive(nginx_pid); }, 3s));
        CHECK(get(http, "api.localhost").empty());
    }

    SUBCASE("a config nginx refuses is never loaded, and the pools it still uses stay") {
        CHECK(get(http, "shop.localhost") == "200 shop /");
        // A new pool for shop (another extension list) and a config nginx
        // refuses: nginx keeps the old config, which still sends shop to the
        // old pool, so that pool must stay open.
        test_util::write_file(shop / "floserver.json", R"({"php": "8.3", "root": "public", "extensions": ["bcmath"]})");
        test_util::write_file(nginx_dir / "conf" / "mime.types", "types { broken");
        st = web.reload();
        CHECK(st["error"].get<std::string>().find("nginx refused") != std::string::npos);
        CHECK(st["nginx"]["running"] == true);
        CHECK(get(http, "shop.localhost") == "200 shop /");
        std::this_thread::sleep_for(1500ms);  // the supervisor's reloads don't ask nginx again or drop it
        CHECK(get(http, "shop.localhost") == "200 shop /");
        CHECK(web.status()["error"].get<std::string>().find("nginx refused") != std::string::npos);
    }

    std::vector<std::uint32_t> pids = {nginx_pid};
    const auto final_status = web.status();
    for (const auto& p : final_status["pools"]) {
        if (p.contains("pids")) {
            for (const auto& pid : p["pids"]) {
                pids.push_back(pid.get<std::uint32_t>());
            }
        }
    }
    web.stop();
    for (const auto pid : pids) {
        CHECK_FALSE(alive(pid));
    }
    CHECK(get(http, "api.localhost").empty());
    // A reload arriving after stop (a client mid-request while quitting)
    // starts nothing again.
    st = web.reload();
    CHECK(st["nginx"]["running"] == false);
    CHECK(st["pools"].empty());
    CHECK(get(http, "api.localhost").empty());
}

TEST_CASE("PHP settings (D20): a series' value, its custom.ini and the project's reach PHP after a reload") {
    const auto nginx = tool("FLOSERVER_TEST_NGINX", "/usr/sbin/nginx");
    const auto php = tool("FLOSERVER_TEST_PHP_CGI", "/usr/bin/php-cgi");
    if (!nginx || !php) {
        MESSAGE("nginx or php-cgi isn't installed here; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path data = tmp.path() / "data";
    install_test_nginx(data, *nginx);
    fake_runtime(data, "php", "8.3.6", "nts");
    fs::create_symlink(*php, runtimes_dir(data) / "php" / "8.3.6" / "php-cgi");

    const fs::path shop = tmp.path() / "shop";
    test_util::write_file(shop / "index.php", "<?php echo ini_get('memory_limit'), ' ', ini_get('max_input_vars');");
    test_util::write_file(shop / "floserver.json", R"({"php": "8.3"})");
    AppConfig app;
    std::string error;
    REQUIRE(add_project(app, shop, "", error));
    app.projects[0].on = true;
    REQUIRE(save_app_config(app_config_file(data), app, error));

    const auto ports = pick_web_ports([](Port p) { return p > 1024 && can_listen_on_loopback(p); });
    REQUIRE(ports);
    CertStore certs(data);
    WebServiceConfig config;
    config.first_app_internal_port = test_util::app_port_base();
    config.data_dir = data;
    config.fixed_ports = WebPorts{static_cast<Port>(ports->http + 21000), static_cast<Port>(ports->https + 21000), true};
    config.reload_every = 1s;
    WebService web(config, certs);
    web.start();
    const Port http = config.fixed_ports->http;
    const auto page = [&] { return get(http, "shop.localhost"); };
    // A pool whose key changed starts afresh: on a busy machine the first
    // request can reach nginx before the new php-cgi answers (502), so each
    // check waits a little, as the other PHP tests do.
    REQUIRE(eventually([&] { return page() == "200 512M 1000"; }));  // FloServer's default, PHP's own

    // The series' value, as Settings -> PHP saves it; the daemon reloads at once.
    ProjectService projects(data);
    ServiceRefusal refusal;
    REQUIRE(projects.php_set("8.3", nlohmann::json(), {{"memory_limit", "256M"}}, refusal));
    (void)web.reload();
    CHECK(eventually([&] { return page() == "200 256M 1000"; }));

    // custom.ini, edited by hand: picked up by the supervisor's own reloads.
    const auto custom = projects.php_custom_ini("8.3", refusal);
    REQUIRE(custom);
    test_util::write_file(*custom, "max_input_vars = 4321\nmemory_limit = 300M\n");
    CHECK(eventually([&] { return page() == "200 300M 4321"; }));

    // The project's own value wins over both.
    REQUIRE(projects.project_php("shop", nlohmann::json(), {{"memory_limit", "1024M"}}, refusal));
    (void)web.reload();
    CHECK(eventually([&] { return page() == "200 1024M 4321"; }));
    web.stop();
}

TEST_CASE("a Node project is forwarded to its own server, WebSockets included, and sleeps when idle") {
    const auto nginx = tool("FLOSERVER_TEST_NGINX", "/usr/sbin/nginx");
    std::optional<fs::path> node;
    for (const char* dir : {"/usr/local/bin", "/usr/bin", "/opt/node22/bin"}) {
        if (!node) {
            node = tool("FLOSERVER_TEST_NODE", (std::string(dir) + "/node").c_str());
        }
    }
    if (!nginx || !node) {
        MESSAGE("nginx or node isn't installed here; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path data = tmp.path() / "data";
    install_test_nginx(data, *nginx);
    fake_runtime(data, "node", "22.0.0", "");
    fs::create_directories(runtimes_dir(data) / "node" / "22.0.0" / "bin");
    fs::create_symlink(fs::canonical(*node), runtimes_dir(data) / "node" / "22.0.0" / "bin" / "node");

    // A server that answers with the URL and Host, and echoes on a WebSocket-style upgrade.
    const fs::path web = tmp.path() / "web";
    test_util::write_file(web / "floserver.json", R"({"node": "22", "command": "exec node server.js"})");
    test_util::write_file(web / "server.js", R"(
        const server = require("http").createServer((req, res) => {
            res.end("node " + req.url + " " + req.headers.host + " " + req.headers["x-forwarded-proto"]);
        });
        server.on("upgrade", (req, socket) => {
            socket.write("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n");
            socket.on("data", (d) => socket.write("echo:" + d));
        });
        server.listen(Number(process.env.PORT), process.env.HOST);
    )");
    AppConfig app;
    std::string error;
    REQUIRE(add_project(app, web, "", error));
    app.projects[0].on = true;
    REQUIRE(save_app_config(app_config_file(data), app, error));

    const auto ports = pick_web_ports([](Port p) { return p > 1024 && can_listen_on_loopback(p); });
    REQUIRE(ports);
    CertStore certs(data);
    WebServiceConfig config;
    config.first_app_internal_port = test_util::app_port_base();
    config.data_dir = data;
    config.fixed_ports = WebPorts{static_cast<Port>(ports->http + 21000), static_cast<Port>(ports->https + 21000), true};
    config.idle_after = 2s;
    config.reload_every = 1s;
    WebService service(config, certs);
    service.start();
    const Port http = config.fixed_ports->http;

    auto st = service.status();
    INFO(st.dump(2));
    REQUIRE(st["nginx"]["running"] == true);
    CHECK(st["sites"]["web"]["app"] == "node");
    CHECK(st["sites"]["web"]["run"] == "sleeping");
    CHECK(st["pools"].empty());

    CHECK(get(http, "web.localhost", "/cart?x=1") == "200 node /cart?x=1 web.localhost http");
    CHECK(service.status()["sites"]["web"]["run"] == "running");
    CHECK(eventually([&] {
        const auto entries = read_request_log(request_log_file(web_dir(data), "web"), 10);
        return !entries.empty() && entries.back().uri == "/cart?x=1";
    }));
    const auto pid = service.status()["apps"]["web"]["pid"].get<std::uint32_t>();

    // An upgraded connection passes both ways through nginx and the relay.
    {
        const int s = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(http);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        timeval tv{10, 0};
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        REQUIRE(connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0);
        const std::string req = "GET /hmr HTTP/1.1\r\nHost: web.localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
        (void)send(s, req.data(), req.size(), 0);
        std::string got;
        char buf[1024];  // NOLINT(modernize-avoid-c-arrays)
        while (got.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = recv(s, buf, sizeof buf, 0);
            if (n <= 0) {
                break;
            }
            got.append(buf, static_cast<std::size_t>(n));
        }
        CHECK(got.starts_with("HTTP/1.1 101"));
        (void)send(s, "ping", 4, 0);
        const ssize_t n = recv(s, buf, sizeof buf, 0);
        CHECK(std::string(buf, static_cast<std::size_t>(std::max<ssize_t>(n, 0))) == "echo:ping");
        // While it's open the app doesn't sleep.
        std::this_thread::sleep_for(3s);
        CHECK(service.status()["sites"]["web"]["run"] == "running");
        close(s);
    }

    // Idle: nginx lets its kept-alive connections go after 10 s, then the
    // idle time (2 s) runs out.
    REQUIRE(eventually([&] { return service.status()["sites"]["web"]["run"] == "sleeping"; }, 25s));
    CHECK(eventually([&] { return !alive(pid); }, 3s));
    CHECK(get(http, "web.localhost", "/again") == "200 node /again web.localhost http");

    // Turned off: the server stops, the address is gone.
    const auto pid2 = service.status()["apps"]["web"]["pid"].get<std::uint32_t>();
    app.projects[0].on = false;
    REQUIRE(save_app_config(app_config_file(data), app, error));
    st = service.reload();
    CHECK_FALSE(st["apps"].contains("web"));
    CHECK(eventually([&] { return !alive(pid2); }, 3s));
    service.stop();
}

TEST_CASE("an Apache project is served by the shared Apache behind nginx, .htaccess and all (D6)") {
    const auto nginx = tool("FLOSERVER_TEST_NGINX", "/usr/sbin/nginx");
    const auto php = tool("FLOSERVER_TEST_PHP_CGI", "/usr/bin/php-cgi");
    const auto apache = tool("FLOSERVER_TEST_APACHE", "/usr/sbin/apache2");
    std::error_code ec;
    const fs::path modules = get_env("FLOSERVER_TEST_APACHE_MODULES").value_or("/usr/lib/apache2/modules");
    if (!nginx || !php || !apache || !fs::exists(modules / "mod_proxy_fcgi.so", ec)) {
        MESSAGE("nginx, php-cgi or Apache with mod_proxy_fcgi isn't installed here; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path data = tmp.path() / "data";
    install_test_nginx(data, *nginx);
    fake_runtime(data, "php", "8.3.6", "nts");
    fs::create_symlink(*php, runtimes_dir(data) / "php" / "8.3.6" / "php-cgi");
    // This machine's Apache as an installed runtime.
    fake_runtime(data, "apache", "2.4.58", "");
    const fs::path apache_dir = runtimes_dir(data) / "apache" / "2.4.58";
    fs::create_directories(apache_dir / "bin");
    fs::create_directories(apache_dir / "conf");
    fs::create_symlink(*apache, apache_dir / "bin" / "apache2");
    fs::create_directory_symlink(modules, apache_dir / "modules");
    fs::copy_file("/etc/mime.types", apache_dir / "conf" / "mime.types", ec);
    if (ec) {
        test_util::write_file(apache_dir / "conf" / "mime.types", "text/plain txt\n");
    }

    // WordPress's own .htaccess: what isn't a file goes to index.php.
    const fs::path wp = tmp.path() / "wp";
    test_util::write_file(wp / "floserver.json", R"({"web": "apache", "php": "8.3"})");
    test_util::write_file(wp / ".htaccess", "RewriteEngine On\nRewriteBase /\nRewriteRule ^index\\.php$ - [L]\n"
                                            "RewriteCond %{REQUEST_FILENAME} !-f\nRewriteCond %{REQUEST_FILENAME} !-d\n"
                                            "RewriteRule . /index.php [L]\n");
    test_util::write_file(wp / "index.php", "<?php echo 'wp ', $_SERVER['REQUEST_URI'], ' ', $_SERVER['SCRIPT_NAME'], ' ',"
                                            " $_SERVER['PATH_INFO'] ?? '-', ' ', $_SERVER['HTTPS'] ?? 'off';");
    test_util::write_file(wp / "readme.txt", "plain file");
    // A second Apache project: the same Apache, its own host.
    const fs::path blog = tmp.path() / "blog";
    test_util::write_file(blog / "floserver.json", R"({"web": "apache", "php": "8.3"})");
    test_util::write_file(blog / "index.php", "<?php echo 'blog';");
    test_util::write_file(wp / ".env", "SECRET=1");
    // PHP off ("php": false): Apache alone, no pool; .php is sent as it is.
    const fs::path raw = tmp.path() / "raw";
    test_util::write_file(raw / "floserver.json", R"({"web": "apache", "php": false})");
    test_util::write_file(raw / "index.php", "<?php echo 'ran';");
    test_util::write_file(raw / "page.html", "raw page");
    // Apache's workers may run as nobody here (root in a container).
    for (const auto& e : fs::recursive_directory_iterator(tmp.path())) {
        fs::permissions(e.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);
    }
    fs::permissions(tmp.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);

    AppConfig app;
    std::string error;
    REQUIRE(add_project(app, wp, "", error));
    REQUIRE(add_project(app, blog, "", error));
    REQUIRE(add_project(app, raw, "", error));
    for (Project& p : app.projects) {
        p.on = true;
    }
    REQUIRE(save_app_config(app_config_file(data), app, error));

    const auto ports = pick_web_ports([](Port p) { return p > 1024 && can_listen_on_loopback(p); });
    REQUIRE(ports);
    CertStore certs(data);
    WebServiceConfig config;
    config.first_app_internal_port = test_util::app_port_base();
    config.data_dir = data;
    config.fixed_ports = WebPorts{static_cast<Port>(ports->http + 22000), static_cast<Port>(ports->https + 22000), true};
    config.idle_after = 2s;
    config.reload_every = 1s;
    WebService service(config, certs);
    service.start();
    const Port http = config.fixed_ports->http;

    auto st = service.status();
    INFO(st.dump(2));
    REQUIRE(st["nginx"]["running"] == true);
    CHECK(st["sites"]["wp"]["app"] == "apache");
    CHECK(st["sites"]["wp"]["run"] == "sleeping");

    const std::string first = get(http, "wp.localhost", "/2026/10/hello-world/");
    INFO(read_small_file(web_dir(data) / "apps" / "_apache.log", 1 << 20).value_or(""));
    INFO(read_small_file(web_dir(data) / "logs" / "apache-error.log", 1 << 20).value_or(""));
    CHECK(first == "200 wp /2026/10/hello-world/ /index.php - off");
    CHECK(service.status()["sites"]["wp"]["run"] == "running");
    CHECK(get(http, "wp.localhost", "/index.php/a/b") == "200 wp /index.php/a/b /index.php /a/b off");
    CHECK(get(http, "wp.localhost", "/readme.txt") == "200 plain file");
    CHECK(get(http, "blog.localhost") == "200 blog");
    CHECK(get(http, "wp.localhost", "/.env").starts_with("404 "));
    CHECK(get(http, "wp.localhost", "/.htaccess").starts_with("404 "));
    // Apache and its pool sleep; the next request wakes both.
    REQUIRE(eventually([&] { return service.status()["sites"]["wp"]["run"] == "sleeping"; }, 25s));
    CHECK(eventually([&] { return service.status()["pools"][0]["state"] == "sleeping"; }, 10s));
    CHECK(get(http, "wp.localhost", "/again") == "200 wp /again /index.php - off");
    CHECK(service.status()["sites"]["raw"]["app"] == "apache");
    CHECK_FALSE(service.status()["sites"]["raw"].contains("pool"));
    CHECK(get(http, "raw.localhost", "/page.html") == "200 raw page");
    CHECK(get(http, "raw.localhost", "/index.php").find("<?php echo 'ran';") != std::string::npos);

    // Only the PHP-off Apache project on: a reload with no pool at all.
    for (Project& p : app.projects) {
        p.on = p.name == "raw";
    }
    REQUIRE(save_app_config(app_config_file(data), app, error));
    st = service.reload();
    INFO(st.dump(2));
    CHECK(st["pools"].empty());
    CHECK(st["sites"]["raw"]["app"] == "apache");
    CHECK_FALSE(st["sites"]["raw"].contains("problem"));
    CHECK(get(http, "raw.localhost", "/page.html") == "200 raw page");

    for (Project& p : app.projects) {
        p.on = false;
    }
    REQUIRE(save_app_config(app_config_file(data), app, error));
    st = service.reload();
    CHECK_FALSE(st["apps"].contains("_apache"));
    service.stop();
}

TEST_CASE("a process listening beyond loopback is seen; one on 127.0.0.1 isn't") {
    const auto listen_on = [](in_addr_t address) {
        const int s = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        addr.sin_addr.s_addr = htonl(address);
        REQUIRE(bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0);
        REQUIRE(listen(s, 1) == 0);
        return s;
    };
    const auto self = static_cast<std::uint32_t>(getpid());
    const int local = listen_on(INADDR_LOOPBACK);
    CHECK(listening_beyond_loopback(self).empty());
    const int wide = listen_on(INADDR_ANY);
    const auto seen = listening_beyond_loopback(self);
    CHECK(seen.size() == 1);
    close(wide);
    close(local);
}

TEST_CASE("Settings > Apache: a module turned on reaches .htaccess; custom.conf Apache refuses keeps the running one") {
    const auto nginx = tool("FLOSERVER_TEST_NGINX", "/usr/sbin/nginx");
    const auto apache = tool("FLOSERVER_TEST_APACHE", "/usr/sbin/apache2");
    std::error_code ec;
    const fs::path modules = get_env("FLOSERVER_TEST_APACHE_MODULES").value_or("/usr/lib/apache2/modules");
    if (!nginx || !apache || !fs::exists(modules / "mod_expires.so", ec) || !fs::exists(modules / "mod_headers.so", ec)) {
        MESSAGE("nginx or Apache with mod_expires isn't installed here; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path data = tmp.path() / "data";
    install_test_nginx(data, *nginx);
    fake_runtime(data, "apache", "2.4.58", "");
    const fs::path apache_dir = runtimes_dir(data) / "apache" / "2.4.58";
    fs::create_directories(apache_dir / "bin");
    fs::create_directories(apache_dir / "conf");
    fs::create_symlink(*apache, apache_dir / "bin" / "apache2");
    fs::create_directory_symlink(modules, apache_dir / "modules");
    test_util::write_file(apache_dir / "conf" / "mime.types", "text/html html\ntext/plain txt\n");

    // A project served by Apache alone (PHP off), whose .htaccess asks for
    // Expires headers only when mod_expires is loaded.
    const fs::path site = tmp.path() / "site";
    test_util::write_file(site / "floserver.json", R"({"web": "apache", "php": false})");
    test_util::write_file(site / "page.html", "the page");
    test_util::write_file(site / ".htaccess", "<IfModule mod_expires.c>\nExpiresActive On\n"
                                              "ExpiresDefault \"access plus 1 hour\"\n</IfModule>\n");
    for (const auto& e : fs::recursive_directory_iterator(tmp.path())) {
        fs::permissions(e.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);
    }
    fs::permissions(tmp.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);

    AppConfig app;
    std::string error;
    REQUIRE(add_project(app, site, "", error));
    app.projects.front().on = true;
    app.projects.front().keep_running = true;  // Apache runs from the start
    ApacheSettings settings;
    settings.modules = {{"expires", false}};
    write_apache_settings(app, settings);
    REQUIRE(save_app_config(app_config_file(data), app, error));

    const auto ports = pick_web_ports([](Port p) { return p > 1024 && can_listen_on_loopback(p); });
    REQUIRE(ports);
    CertStore certs(data);
    WebServiceConfig config;
    config.first_app_internal_port = test_util::app_port_base();
    config.data_dir = data;
    config.fixed_ports = WebPorts{static_cast<Port>(ports->http + 23000), static_cast<Port>(ports->https + 23000), true};
    config.reload_every = 1s;
    WebService service(config, certs);
    service.start();
    const Port http = config.fixed_ports->http;
    const auto apache_pid = [&]() -> std::optional<std::uint32_t> {
        const auto st = service.status();
        if (!st["apps"].contains("_apache") || st["apps"]["_apache"]["state"] != "running" ||
            !st["apps"]["_apache"].contains("pid")) {
            return std::nullopt;
        }
        return st["apps"]["_apache"]["pid"].get<std::uint32_t>();
    };
    INFO(read_small_file(web_dir(data) / "apps" / "_apache.log", 1 << 20).value_or(""));
    INFO(read_small_file(web_dir(data) / "logs" / "apache-error.log", 1 << 20).value_or(""));

    // expires is off: no header.
    std::string reply = get_raw(http, "site.localhost", "/page.html");
    REQUIRE(reply.starts_with("HTTP/1.1 200"));
    CHECK(reply.find("\r\nExpires:") == std::string::npos);
    CHECK(service.status()["apache"]["modules"].dump().find("\"expires\"") == std::string::npos);
    REQUIRE(eventually([&] { return apache_pid().has_value(); }));
    const auto first_pid = *apache_pid();

    // Turned on (Settings > Apache): the running Apache comes back with it by itself.
    settings.modules.clear();
    write_apache_settings(app, settings);
    REQUIRE(save_app_config(app_config_file(data), app, error));
    (void)service.reload();
    CHECK(eventually([&] { return apache_pid().has_value() && *apache_pid() != first_pid; }));
    CHECK(eventually([&] {
        return get_raw(http, "site.localhost", "/page.html").find("\r\nExpires:") != std::string::npos;
    }, 20s));
    CHECK(service.status()["apache"]["modules"].dump().find("\"expires\"") != std::string::npos);

    // custom.conf with a line Apache refuses: `httpd -t` says so, and the
    // running Apache keeps its config (not restarted, still serving).
    REQUIRE(eventually([&] { return apache_pid().has_value(); }));
    const auto good_pid = *apache_pid();
    test_util::write_file(apache_custom_conf_file(data), "Header set X-Mine yes\nBogusDirective on\n");
    auto st = service.reload();
    INFO(st.dump(2));
    REQUIRE(st["apache"].is_object());
    REQUIRE(st["apache"].contains("refused"));
    CHECK(st["apache"]["refused"].get<std::string>().find("BogusDirective") != std::string::npos);
    std::this_thread::sleep_for(1500ms);  // a reload or two by the supervisor: still the same Apache
    CHECK(apache_pid() == good_pid);
    reply = get_raw(http, "site.localhost", "/page.html");
    CHECK(reply.starts_with("HTTP/1.1 200"));
    CHECK(reply.find("\r\nExpires:") != std::string::npos);
    CHECK(reply.find("X-Mine") == std::string::npos);

    // Fixed: tested, used, and the error goes.
    test_util::write_file(apache_custom_conf_file(data), "# mine\nHeader set X-Mine yes\nListen 0.0.0.0:1\n");
    CHECK(eventually([&] { return get_raw(http, "site.localhost", "/page.html").find("\r\nX-Mine: yes") != std::string::npos; },
                     20s));
    st = service.status();
    CHECK_FALSE(st["apache"].contains("refused"));
    std::string final_error;
    const auto final_text = service.apache_final_config(final_error);
    REQUIRE(final_text);
    CHECK(final_text->find("Header set X-Mine yes") != std::string::npos);
    CHECK(final_text->find("0.0.0.0") == std::string::npos);  // the Listen line was left out
    // Running: it was checked for listeners beyond loopback, and has none.
    CHECK_FALSE(service.status()["apache"].contains("refused"));
    REQUIRE(eventually([&] { return apache_pid().has_value(); }));
    CHECK(listening_beyond_loopback(*apache_pid()).empty());

    // Lines `httpd -t` passes but Apache can't start with (a log that's a
    // folder): the Apache that ran comes back with the choices it ran with.
    fs::create_directories(web_dir(data) / "logs" / "a-folder");
    test_util::write_file(apache_custom_conf_file(data),
                          "Header set X-Mine yes\nHeader set X-Two yes\nCustomLog \"" +
                              path_to_utf8(web_dir(data) / "logs" / "a-folder") + "\" common\n");
    CHECK(eventually([&] {
        const auto s = service.status();
        return s["apache"].is_object() && s["apache"].contains("refused") &&
               s["apache"]["refused"].get<std::string>().find("didn't start") != std::string::npos;
    }, 20s));
    CHECK(eventually([&] {
        const std::string r = get_raw(http, "site.localhost", "/page.html");
        return r.starts_with("HTTP/1.1 200") && r.find("\r\nX-Mine: yes") != std::string::npos &&
               r.find("X-Two") == std::string::npos;
    }, 20s));
    CHECK(eventually([&] { return apache_pid().has_value(); }));
    service.stop();
}

TEST_CASE("shared sites: the www folder at localhost/<folder>/ and <folder>.localhost, with nginx or Apache (D19)") {
    const auto nginx = tool("FLOSERVER_TEST_NGINX", "/usr/sbin/nginx");
    const auto php = tool("FLOSERVER_TEST_PHP_CGI", "/usr/bin/php-cgi");
    const auto apache = tool("FLOSERVER_TEST_APACHE", "/usr/sbin/apache2");
    std::error_code ec;
    const fs::path modules = get_env("FLOSERVER_TEST_APACHE_MODULES").value_or("/usr/lib/apache2/modules");
    if (!nginx || !php) {
        MESSAGE("nginx or php-cgi isn't installed here; skipped");
        return;
    }
    const bool can_apache = apache && fs::exists(modules / "mod_vhost_alias.so", ec);
    for (const bool use_apache : {false, true}) {
        if (use_apache && !can_apache) {
            MESSAGE("Apache with mod_vhost_alias isn't installed here; the Apache half skipped");
            continue;
        }
        CAPTURE(use_apache);
        const test_util::TempDir tmp;
        const fs::path data = tmp.path() / "data";
        install_test_nginx(data, *nginx);
        fake_runtime(data, "php", "8.3.6", "nts");
        fs::create_symlink(*php, runtimes_dir(data) / "php" / "8.3.6" / "php-cgi");
        if (use_apache) {
            fake_runtime(data, "apache", "2.4.58", "");
            const fs::path apache_dir = runtimes_dir(data) / "apache" / "2.4.58";
            fs::create_directories(apache_dir / "bin");
            fs::create_directories(apache_dir / "conf");
            fs::create_symlink(*apache, apache_dir / "bin" / "apache2");
            fs::create_directory_symlink(modules, apache_dir / "modules");
            fs::copy_file("/etc/mime.types", apache_dir / "conf" / "mime.types", ec);
            if (ec) {
                test_util::write_file(apache_dir / "conf" / "mime.types", "text/html html\ntext/plain txt\n");
            }
        }
        const fs::path www = tmp.path() / "www";
        test_util::write_file(www / "blog" / "index.php", "<?php echo 'blog ', $_SERVER['SCRIPT_NAME'];");
        test_util::write_file(www / "blog" / "about.php", "<?php echo 'about';");
        test_util::write_file(www / "site" / "index.html", "static site");
        test_util::write_file(www / "shop" / "index.php", "<?php echo 'www shop';");
        test_util::write_file(www / "blog" / ".env", "SECRET=1");
        // A project called shop: shop.localhost is its.
        const fs::path project = tmp.path() / "shop-project";
        test_util::write_file(project / "index.html", "project shop");
        for (const auto& e : fs::recursive_directory_iterator(tmp.path())) {
            fs::permissions(e.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);
        }
        fs::permissions(tmp.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);

        AppConfig app;
        std::string error;
        REQUIRE(add_project(app, project, "shop", error));
        app.projects.front().on = true;
        SharedConfig shared;
        shared.on = true;
        shared.dir = www;
        shared.web = use_apache ? WebServer::Apache : WebServer::Nginx;
        write_shared_config(app, shared);
        REQUIRE(save_app_config(app_config_file(data), app, error));

        const auto ports = pick_web_ports([](Port p) { return p > 1024 && can_listen_on_loopback(p); });
        REQUIRE(ports);
        CertStore certs(data);
        WebServiceConfig config;
        config.first_app_internal_port = test_util::app_port_base();
        config.data_dir = data;
        config.fixed_ports =
            WebPorts{static_cast<Port>(ports->http + 23000), static_cast<Port>(ports->https + 23000), true};
        config.reload_every = 1s;
        WebService service(config, certs);
        service.start();
        const Port http = config.fixed_ports->http;

        const auto st = service.status();
        INFO(st.dump(2));
        INFO(read_small_file(web_dir(data) / "nginx.conf", 1 << 20).value_or(""));
        INFO(read_small_file(web_dir(data) / "logs" / "apache-error.log", 1 << 20).value_or(""));
        REQUIRE(st["shared"].is_object());
        CHECK(st["shared"]["address"] == "http://localhost:" + std::to_string(http));

        const std::string list = get(http, "localhost");
        CHECK(list.starts_with("200 "));
        CHECK(list.find("Shared sites") != std::string::npos);
        CHECK(list.find("/blog/") != std::string::npos);
        CHECK(get(http, "localhost", "/blog/") == "200 blog /blog/index.php");
        // The list page is in shared sites' request log too.
        const auto entries = read_request_log(request_log_file(web_dir(data), kSharedSiteName), 50);
        CHECK(std::any_of(entries.begin(), entries.end(), [](const RequestLogEntry& e) { return e.uri == "/"; }));
        CHECK(get(http, "localhost", "/blog/about.php") == "200 about");
        CHECK(get(http, "blog.localhost") == "200 blog /index.php");
        CHECK(get(http, "site.localhost") == "200 static site");
        CHECK(get(http, "localhost", "/site/") == "200 static site");
        // The project keeps its name; the folder still opens by its path.
        CHECK(get(http, "shop.localhost") == "200 project shop");
        CHECK(get(http, "localhost", "/shop/") == "200 www shop");
        CHECK(get(http, "localhost", "/blog/.env").starts_with("404 "));
        CHECK(get(http, "blog.localhost", "/.env").starts_with("404 "));
        CHECK(get(http, "nothing-here.localhost").starts_with("404 "));
        // The www folder's own index replaces the list.
        test_util::write_file(www / "index.php", "<?php echo 'my own index ', $_SERVER['REQUEST_URI'];");
        fs::permissions(www / "index.php", fs::perms::others_read, fs::perm_options::add, ec);
        CHECK(get(http, "localhost") == "200 my own index /");  // "/", not /index.php, with Apache too
        // A project that's off keeps its name: no www folder takes it.
        app.projects.front().on = false;
        REQUIRE(save_app_config(app_config_file(data), app, error));
        (void)service.reload();
        // nginx takes the new config within a moment.
        CHECK(eventually([&] { return get(http, "shop.localhost").starts_with("404 There's no FloServer project"); }, 10s));
        INFO(get(http, "shop.localhost"));
        CHECK(get(http, "localhost", "/shop/") == "200 www shop");
        // The list page follows new folders.
        fs::remove(www / "index.php");
        test_util::write_file(www / "newsite" / "index.html", "new");
        CHECK(eventually([&] { return get(http, "localhost").find("/newsite/") != std::string::npos; }, 5s));

        // Off: localhost is no one's again.
        shared.on = false;
        write_shared_config(app, shared);
        REQUIRE(save_app_config(app_config_file(data), app, error));
        CHECK(service.reload()["shared"].is_null());
        // Nothing is served now (the project is off too), so nginx may be stopped.
        const std::string after = get(http, "blog.localhost");
        CHECK((after.empty() || after.starts_with("404 ")));
        service.stop();
    }
}

namespace {

// HOME set to a folder of the test's own while it runs (Linux's trust
// stores are under it), as it was afterwards.
class HomeFor {
public:
    explicit HomeFor(const fs::path& home) {
        fs::create_directories(home);
        if (const char* old = std::getenv("HOME")) {  // NOLINT(concurrency-mt-unsafe): tests run one at a time
            old_ = old;
        }
        ::setenv("HOME", home.c_str(), 1);  // NOLINT(concurrency-mt-unsafe): as above
    }
    ~HomeFor() {
        if (old_) {
            ::setenv("HOME", old_->c_str(), 1);  // NOLINT(concurrency-mt-unsafe): as above
        } else {
            ::unsetenv("HOME");  // NOLINT(concurrency-mt-unsafe): as above
        }
    }
    HomeFor(const HomeFor&) = delete;
    HomeFor& operator=(const HomeFor&) = delete;
    HomeFor(HomeFor&&) = delete;
    HomeFor& operator=(HomeFor&&) = delete;

private:
    std::optional<std::string> old_;
};

}  // namespace

TEST_CASE("Settings > Ports & HTTPS with real nginx: the ports asked for, http to https, https://localhost/<folder>/") {
    const auto nginx = tool("FLOSERVER_TEST_NGINX", "/usr/sbin/nginx");
    const auto php = tool("FLOSERVER_TEST_PHP_CGI", "/usr/bin/php-cgi");
    if (!nginx || !php) {
        MESSAGE("nginx or php-cgi isn't installed here; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path data = tmp.path() / "data";
    CertStore certs(data);
    std::string error;
    const auto ca = certs.ensure_ca(error);
    if (!ca) {
        MESSAGE("no certificate authority on this build (" << error << "); skipped");
        return;
    }
    // HTTPS is served once the CA is trusted (D36.7): trusted here in a
    // home of the test's own (Chromium's NSS store, through certutil).
    if (!first_on_path("certutil")) {
        MESSAGE("certutil (libnss3-tools) isn't installed here; skipped");
        return;
    }
    const HomeFor home(tmp.path() / "home");
    {
        bool cancelled = false;
        REQUIRE_MESSAGE(trust_ca(ca->der, cancelled, error), error);
    }
    install_test_nginx(data, *nginx);
    fake_runtime(data, "php", "8.3.6", "nts");
    fs::create_symlink(*php, runtimes_dir(data) / "php" / "8.3.6" / "php-cgi");
    const fs::path shop = tmp.path() / "shop";
    test_util::write_file(shop / "index.php", "<?php echo 'shop ', $_SERVER['HTTPS'] ?? 'off';");
    const fs::path www = tmp.path() / "www";
    test_util::write_file(www / "blog" / "index.php", "<?php echo 'blog ', $_SERVER['HTTPS'] ?? 'off';");
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(tmp.path())) {
        fs::permissions(e.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);
    }
    fs::permissions(tmp.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);

    // Two pairs nobody here uses: asked for in config.json, no fixed ports.
    const auto free_pair = [](Port from) -> std::optional<WebPorts> {
        for (Port http = from; http < from + 200; http = static_cast<Port>(http + 2)) {
            const auto https = static_cast<Port>(http + 1);
            if (can_listen_on_loopback(http) && can_listen_on_loopback(https)) {
                return WebPorts{http, https, false};
            }
        }
        return std::nullopt;
    };
    const auto first = free_pair(24100);
    const auto second = free_pair(24400);
    REQUIRE(first);
    REQUIRE(second);

    AppConfig app;
    REQUIRE(add_project(app, shop, "", error));
    app.projects.front().on = true;
    SharedConfig shared;
    shared.on = true;
    shared.dir = www;
    shared.web = WebServer::Nginx;
    write_shared_config(app, shared);
    WebSettings settings;
    settings.ports = PortChoice::Custom;
    settings.http_port = first->http;
    settings.https_port = first->https;
    settings.shared_https = true;
    write_web_settings(app, settings);
    REQUIRE(save_app_config(app_config_file(data), app, error));

    WebServiceConfig config;
    config.first_app_internal_port = test_util::app_port_base();
    config.data_dir = data;
    config.reload_every = 1s;
    WebService service(config, certs);
    service.start();
    auto st = service.status();
    INFO(st.dump(2));
    INFO(read_small_file(web_dir(data) / "nginx.conf", 1 << 20).value_or(""));
    REQUIRE(st["nginx"]["running"] == true);
    CHECK(st["nginx"]["http_port"] == first->http);
    CHECK(service.ports_in_use() == WebPorts{first->http, first->https, false});
    const std::string https_suffix = ":" + std::to_string(first->https);
    CHECK(st["sites"]["shop"]["address"] == "https://shop.localhost" + https_suffix);
    CHECK(st["shared"]["address"] == "https://localhost" + https_suffix);

    // http redirects to https, path and query kept; <folder>.localhost stays http.
    std::string reply = get_raw(first->http, "shop.localhost", "/cart?x=1");
    CHECK(reply.starts_with("HTTP/1.1 302"));
    CHECK(reply.find("Location: https://shop.localhost" + https_suffix + "/cart?x=1\r\n") != std::string::npos);
    reply = get_raw(first->http, "localhost", "/blog/");
    CHECK(reply.starts_with("HTTP/1.1 302"));
    CHECK(reply.find("Location: https://localhost" + https_suffix + "/blog/\r\n") != std::string::npos);
    CHECK(get(first->http, "blog.localhost") == "200 blog off");

    // Over https, the certificates check out against FloServer's CA.
    const bool have_curl = fs::is_regular_file("/usr/bin/curl", ec);
    if (have_curl) {
        CHECK(curl_https(ca->certificate, "localhost", first->https, "/blog/") == "blog on");
        CHECK(curl_https(ca->certificate, "shop.localhost", first->https) == "shop on");
        // The list page links each folder's own address on the http port.
        const std::string list = curl_https(ca->certificate, "localhost", first->https);
        CHECK(list.find("https://localhost" + https_suffix + "/blog/") != std::string::npos);
        CHECK(list.find("http://blog.localhost:" + std::to_string(first->http) + "/") != std::string::npos);
    } else {
        MESSAGE("curl isn't installed here; the https requests skipped");
    }

    // Other ports, HTTPS off: nginx moves, the addresses follow, no redirect.
    settings.http_port = second->http;
    settings.https_port = second->https;
    settings.https = false;
    settings.shared_https = false;
    write_web_settings(app, settings);
    REQUIRE(save_app_config(app_config_file(data), app, error));
    st = service.reload();
    CHECK(st["nginx"]["http_port"] == second->http);
    CHECK(st["sites"]["shop"]["address"] == "http://shop.localhost:" + std::to_string(second->http));
    CHECK(st["shared"]["address"] == "http://localhost:" + std::to_string(second->http));
    CHECK(get(second->http, "shop.localhost") == "200 shop off");
    CHECK(get(second->http, "localhost", "/blog/") == "200 blog off");
    CHECK(eventually([&] { return get(first->http, "shop.localhost").empty(); }, 5s));

    // A port asked for that another program holds: said, and nginx stays on
    // a free pair; once it's free, nginx moves there by itself.
    const auto third = free_pair(24700);
    REQUIRE(third);
    {
        const int holder = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(third->http);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(bind(holder, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0);
        REQUIRE(listen(holder, 1) == 0);
        settings.http_port = third->http;
        settings.https_port = third->https;
        write_web_settings(app, settings);
        REQUIRE(save_app_config(app_config_file(data), app, error));
        st = service.reload();
        close(holder);
        CHECK(st["nginx"]["ports_taken"] == nlohmann::json::array({third->http}));
        CHECK(st["nginx"]["running"] == true);
        CHECK(st["nginx"]["http_port"] != third->http);
        const auto http = st["nginx"]["http_port"].get<Port>();
        CHECK(get(http, "shop.localhost") == "200 shop off");
    }
    st = service.reload();
    CHECK(st["nginx"]["http_port"] == third->http);
    CHECK_FALSE(st["nginx"].contains("ports_taken"));
    CHECK(st["sites"]["shop"]["address"] == "http://shop.localhost:" + std::to_string(third->http));
    CHECK(get(third->http, "shop.localhost") == "200 shop off");
    service.stop();
}

TEST_CASE("Settings > Ports & HTTPS with real nginx: a refused config keeps the old nginx; a shared port moves back") {
    const auto nginx = tool("FLOSERVER_TEST_NGINX", "/usr/sbin/nginx");
    const auto php = tool("FLOSERVER_TEST_PHP_CGI", "/usr/bin/php-cgi");
    if (!nginx || !php) {
        MESSAGE("nginx or php-cgi isn't installed here; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path data = tmp.path() / "data";
    install_test_nginx(data, *nginx);
    const fs::path site = tmp.path() / "site";
    test_util::write_file(site / "index.html", "site");
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(tmp.path())) {
        fs::permissions(e.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);
    }
    fs::permissions(tmp.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);

    // Three ports in a row nobody here uses: A, A+1, A+2.
    Port a = 0;
    for (Port p = 25100; p < 25400; p = static_cast<Port>(p + 3)) {
        if (can_listen_on_loopback(p) && can_listen_on_loopback(static_cast<Port>(p + 1)) &&
            can_listen_on_loopback(static_cast<Port>(p + 2))) {
            a = p;
            break;
        }
    }
    REQUIRE(a != 0);
    const auto b = static_cast<Port>(a + 1);
    const auto c = static_cast<Port>(a + 2);

    AppConfig app;
    std::string error;
    REQUIRE(add_project(app, site, "", error));
    app.projects.front().on = true;
    WebSettings settings;
    settings.ports = PortChoice::Custom;
    settings.http_port = a;
    settings.https_port = c;
    write_web_settings(app, settings);
    REQUIRE(save_app_config(app_config_file(data), app, error));

    CertStore certs(data);
    WebServiceConfig config;
    config.first_app_internal_port = test_util::app_port_base();
    config.data_dir = data;
    config.reload_every = 1h;  // reloads only when the test asks
    WebService service(config, certs);
    service.start();
    auto st = service.status();
    INFO(st.dump(2));
    REQUIRE(st["nginx"]["http_port"] == a);
    REQUIRE(get(a, "site.localhost") == "200 site");

    // Other ports, but nginx refuses the new config: the old nginx keeps
    // serving on its ports, and the reason is said, also on later reloads.
    const fs::path mime = runtimes_dir(data) / "nginx" / "1.24.0" / "conf" / "mime.types";
    const std::string good_mime = read_small_file(mime, 1 << 20).value_or("");
    test_util::write_file(mime, "types { this is broken");
    settings.http_port = b;
    write_web_settings(app, settings);
    REQUIRE(save_app_config(app_config_file(data), app, error));
    for (int i = 0; i < 2; ++i) {
        st = service.reload();
        CHECK(st["nginx"]["running"] == true);
        CHECK(st["nginx"]["http_port"] == a);
        // contains()/at(): GCC -O3 sees a null dereference inside value().
        CHECK((st.contains("error") ? st.at("error").get<std::string>() : std::string())
                  .find("nginx refused the new settings") != std::string::npos);
        CHECK(st["sites"]["site"]["address"] == "http://site.localhost:" + std::to_string(a));
        CHECK(get(a, "site.localhost") == "200 site");
    }
    CHECK(service.ports_in_use() == WebPorts{a, c, false});

    // Fixed: the next change goes through. B held by another program: the
    // automatic pair, with B taken; C stays nginx's own.
    test_util::write_file(mime, good_mime);
    const int holder = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(b);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(holder, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0);
    REQUIRE(listen(holder, 1) == 0);
    settings.https = false;  // a new text, so it isn't the refused one
    write_web_settings(app, settings);
    REQUIRE(save_app_config(app_config_file(data), app, error));
    st = service.reload();
    CHECK(st["nginx"]["ports_taken"] == nlohmann::json::array({b}));
    const auto fallback = st["nginx"]["http_port"].get<Port>();
    CHECK(fallback != b);
    CHECK(get(fallback, "site.localhost") == "200 site");

    // B free again: nginx moves to B and C, even though C's https port may
    // be the fallback's own.
    close(holder);
    st = service.reload();
    CHECK(st["nginx"]["http_port"] == b);
    CHECK(st["nginx"]["https_port"] == c);
    CHECK_FALSE(st["nginx"].contains("ports_taken"));
    CHECK(get(b, "site.localhost") == "200 site");
    service.stop();
}

TEST_CASE("Settings > Ports & HTTPS: custom ports taken, a fallback sharing the https port; nginx moves back once free") {
    // The https port asked for is the fallback's own: nginx holds it, which
    // mustn't count as taken when it moves.
    const auto nginx = tool("FLOSERVER_TEST_NGINX", "/usr/sbin/nginx");
    const auto php = tool("FLOSERVER_TEST_PHP_CGI", "/usr/bin/php-cgi");
    if (!nginx || !php) {
        MESSAGE("nginx or php-cgi isn't installed here; skipped");
        return;
    }
    // As custom 8081/8443 with the fallback 8080/8443, one pair further on
    // (8080-8088 are made "taken"), so other tests' 8080 doesn't matter.
    constexpr Port kFallbackHttp = 8089;
    constexpr Port kHttps = 8452;
    constexpr Port kWanted = 8091;
    if (!can_listen_on_loopback(kFallbackHttp) || !can_listen_on_loopback(kWanted) || !can_listen_on_loopback(kHttps)) {
        MESSAGE("8089, 8091 or 8452 is in use here; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path data = tmp.path() / "data";
    install_test_nginx(data, *nginx);
    const fs::path site = tmp.path() / "site";
    test_util::write_file(site / "index.html", "site");
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(tmp.path())) {
        fs::permissions(e.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);
    }
    fs::permissions(tmp.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);

    std::atomic<bool> wanted_taken{true};
    WebServiceConfig config;
    config.first_app_internal_port = test_util::app_port_base();
    config.data_dir = data;
    config.reload_every = 1h;  // reloads only when the test asks
    // 80/443 and 8080-8088 are someone else's; the wanted port too, until
    // the test lets go of it.
    config.probe = [&](Port p) {
        if (p == 80 || p == 443 || (p >= 8080 && p < kFallbackHttp) || (p == kWanted && wanted_taken.load())) {
            return false;
        }
        return can_listen_on_loopback(p);
    };
    AppConfig app;
    std::string error;
    REQUIRE(add_project(app, site, "", error));
    app.projects.front().on = true;
    WebSettings settings;
    settings.ports = PortChoice::Custom;
    settings.http_port = kWanted;
    settings.https_port = kHttps;
    write_web_settings(app, settings);
    REQUIRE(save_app_config(app_config_file(data), app, error));
    CertStore certs(data);
    WebService service(config, certs);
    service.start();
    auto st = service.status();
    INFO(st.dump(2));
    REQUIRE(st["nginx"]["http_port"] == kFallbackHttp);
    REQUIRE(st["nginx"]["https_port"] == kHttps);
    CHECK(st["nginx"]["ports_taken"] == nlohmann::json::array({kWanted}));

    wanted_taken = false;
    st = service.reload();
    CHECK(st["nginx"]["http_port"] == kWanted);
    CHECK(st["nginx"]["https_port"] == kHttps);
    CHECK_FALSE(st["nginx"].contains("ports_taken"));
    CHECK(get(kWanted, "site.localhost") == "200 site");
    service.stop();
}

namespace {

// A header's value in a raw reply ("Location"), or "".
std::string header_of(const std::string& reply, const std::string& name) {
    const std::string key = "\r\n" + name + ": ";
    const auto at = reply.find(key);
    if (at == std::string::npos) {
        return "";
    }
    const auto start = at + key.size();
    return reply.substr(start, reply.find("\r\n", start) - start);
}

}  // namespace

TEST_CASE("phpMyAdmin with real nginx and php-cgi: the one-click login through FloServer's signon script") {
    const auto nginx = tool("FLOSERVER_TEST_NGINX", "/usr/sbin/nginx");
    const auto php = tool("FLOSERVER_TEST_PHP_CGI", "/usr/bin/php-cgi");
    if (!nginx || !php) {
        MESSAGE("nginx or php-cgi isn't installed here; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path data = tmp.path() / "data";
    install_test_nginx(data, *nginx);
    fake_runtime(data, "php", "8.3.6", "nts");
    fs::create_symlink(*php, runtimes_dir(data) / "php" / "8.3.6" / "php-cgi");
    // A fake phpMyAdmin: its page reads config.inc.php (through the stub
    // FloServer writes) and prints the signon session it would sign in with.
    fake_runtime(data, "phpmyadmin", "5.2.3", "");
    const fs::path pma = runtimes_dir(data) / "phpmyadmin" / "5.2.3";
    test_util::write_file(pma / "index.php", R"PHP(<?php
require __DIR__ . '/config.inc.php';
$name = null;
foreach ($_COOKIE as $k => $v) {
    if (strncmp((string) $k, 'FloServerSignon_', 16) === 0) {
        $name = (string) $k;
    }
}
$server = $cfg['Servers'][1];
if ($name === null) {
    echo 'form ', $server['auth_type'], ' ', $cfg['DefaultLang'], ' ', $server['verbose'], ' ', $server['port'];
    exit;
}
session_save_path($cfg['SessionSavePath']);
session_name($name);
session_id($_COOKIE[$name]);
session_start();
$s = $_SESSION;
echo $server['auth_type'], ' ', $s['PMA_single_signon_user'] ?? '-', ' ', $s['PMA_single_signon_password'] ?? '-', ' ',
    $s['PMA_single_signon_host'] ?? '-', ' ', $s['PMA_single_signon_port'] ?? '-', ' ',
    $s['PMA_single_signon_cfgupdate']['only_db'] ?? '-';
)PHP");
    test_util::write_file(pma / "setup" / "index.php", "<?php echo 'setup';");
    test_util::write_file(pma / "examples" / "signon.php", "<?php echo 'example';");
    std::error_code ec;
    fs::permissions(tmp.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);

    const AppConfig app;
    std::string error;
    REQUIRE(save_app_config(app_config_file(data), app, error));
    const SecretStore secrets(data);
    PhpMyAdminConfigWriter writer(data, secrets, [] { return std::vector<PhpMyAdminServer>{{"11.4", 3307}}; });

    const auto ports = pick_web_ports([](Port p) { return p > 1024 && can_listen_on_loopback(p); });
    REQUIRE(ports);
    CertStore certs(data);
    WebServiceConfig config;
    config.first_app_internal_port = test_util::app_port_base();
    config.data_dir = data;
    config.fixed_ports = WebPorts{static_cast<Port>(ports->http + 23000), static_cast<Port>(ports->https + 23000), true};
    config.reload_every = 1s;
    config.phpmyadmin_config = [&writer] {
        std::string ignored;
        (void)writer.update(ignored);
    };
    WebService web(config, certs);
    web.start();
    const Port http = config.fixed_ports->http;
    const std::string host = "phpmyadmin.localhost";
    REQUIRE(eventually([&] {
        const nlohmann::json s = web.status().at("phpmyadmin");
        return s.is_object() && s.contains("address") &&
               s.at("address").get<std::string>() == "http://phpmyadmin.localhost:" + std::to_string(http);
    }));
    CHECK(web.status().at("phpmyadmin").at("version").get<std::string>() == "5.2.3");
    CHECK(fs::is_regular_file(pma / "config.inc.php"));

    // Opened directly: phpMyAdmin's own login form, with FloServer's settings.
    CHECK(eventually([&] { return get(http, host, "/index.php") == "200 form cookie en MariaDB 11.4 3307"; }));
    // Never served: the setup script, the examples, the config, hidden files.
    CHECK(get(http, host, "/setup/index.php").starts_with("404 "));
    CHECK(get(http, host, "/examples/signon.php").starts_with("404 "));
    CHECK(get(http, host, "/config.inc.php").starts_with("404 "));
    CHECK(get(http, host, "/.floserver-runtime.json").starts_with("404 "));

    const PhpMyAdminPaths paths = phpmyadmin_paths(data);
    const auto login = [&](std::optional<std::string> only_db) {
        SignonLogin l;
        l.server = 1;
        l.series = "11.4";
        l.user = only_db ? *only_db : "root";
        l.password = only_db ? "shop-pass" : "root-pass";
        l.port = 3307;
        l.only_db = std::move(only_db);
        std::string e;
        auto token = create_signon_token(paths.tokens, l, std::chrono::system_clock::now(), e);
        REQUIRE_MESSAGE(token, e);
        return *token;
    };

    // A token signs in once: a session cookie, then phpMyAdmin.
    const std::string token = login(std::nullopt);
    const std::string reply = get_raw(http, host, "/floserver-signon.php?token=" + token + "&lang=ar");
    CHECK(reply.starts_with("HTTP/1.1 303"));
    CHECK(header_of(reply, "Location") == "./index.php?route=/&server=1&lang=ar");
    CHECK(header_of(reply, "Cache-Control").starts_with("no-store"));
    const std::string set_cookie = header_of(reply, "Set-Cookie");
    CHECK(set_cookie.starts_with("FloServerSignon_11_4="));
    CHECK(set_cookie.find("HttpOnly") != std::string::npos);
    CHECK(set_cookie.find("SameSite=Lax") != std::string::npos);
    CHECK(set_cookie.find("secure") == std::string::npos);  // plain http here
    const std::string cookie = "Cookie: " + set_cookie.substr(0, set_cookie.find(';')) + "\r\n";
    CHECK(get(http, host, "/index.php") == "200 form cookie en MariaDB 11.4 3307");
    const auto signed_in = get_raw(http, host, "/index.php", cookie);
    CHECK(signed_in.substr(signed_in.find("\r\n\r\n") + 4) == "signon root root-pass 127.0.0.1 3307 -");
    CHECK(fs::is_empty(paths.tokens));  // claimed and deleted

    // Used, expired, malformed or missing tokens are refused.
    const auto refused = [&](const std::string& query) {
        const std::string r = get(http, host, "/floserver-signon.php" + query);
        return r.starts_with("403 ") && r.find("expired or was already used") != std::string::npos;
    };
    CHECK(refused("?token=" + token));
    const std::string old = login(std::nullopt);
    {
        const fs::path file = paths.tokens / (old + ".json");
        auto doc = nlohmann::json::parse(test_util::read_file(file));
        doc.at("expires") = doc.at("expires").get<std::int64_t>() - 120;
        test_util::write_file(file, doc.dump());
    }
    CHECK(refused("?token=" + old));
    CHECK_FALSE(fs::exists(paths.tokens / (old + ".json")));
    CHECK(refused("?token=" + std::string(64, 'g')));
    CHECK(refused("?token=..%2F..%2Fconfig"));
    CHECK(refused("?token[]=x"));
    CHECK(refused(""));
    test_util::write_file(paths.tokens / (std::string(64, 'c') + ".json"), R"({"expires": 1})");
    CHECK(refused("?token=" + std::string(64, 'c')));

    // Two requests with one token at the same time: only one signs in.
    {
        const std::string both = login(std::nullopt);
        std::array<std::string, 2> got;
        std::thread a([&] { got[0] = get_raw(http, host, "/floserver-signon.php?token=" + both); });
        std::thread b([&] { got[1] = get_raw(http, host, "/floserver-signon.php?token=" + both); });
        a.join();
        b.join();
        const auto won = std::count_if(got.begin(), got.end(),
                                       [](const std::string& r) { return r.starts_with("HTTP/1.1 303"); });
        const auto lost = std::count_if(got.begin(), got.end(),
                                        [](const std::string& r) { return r.starts_with("HTTP/1.1 403"); });
        CHECK(won == 1);
        CHECK(lost == 1);
    }

    // A token nobody used is removed by the service's own reloads once it expires.
    {
        const std::string unused = login(std::nullopt);
        const fs::path file = paths.tokens / (unused + ".json");
        fs::last_write_time(file, fs::file_time_type::clock::now() - kSignonTokenLife - 5s);
        CHECK(eventually([&] { return !fs::exists(file); }, 5s));
    }

    // A project's login: its own user, its database only, replacing root's.
    const std::string project = login(std::string("shop"));
    const std::string second = get_raw(http, host, "/floserver-signon.php?token=" + project + "&lang=xx",
                                       cookie);
    CHECK(header_of(second, "Location") == "./index.php?route=/&server=1");  // an unknown language is left out
    const std::string second_cookie = header_of(second, "Set-Cookie");
    REQUIRE(second_cookie.starts_with("FloServerSignon_11_4="));
    const std::string cookie2 = "Cookie: " + second_cookie.substr(0, second_cookie.find(';')) + "\r\n";
    CHECK(second_cookie.substr(0, second_cookie.find(';')) != set_cookie.substr(0, set_cookie.find(';')));
    const auto as_project = get_raw(http, host, "/index.php", cookie2);
    CHECK(as_project.substr(as_project.find("\r\n\r\n") + 4) == "signon shop shop-pass 127.0.0.1 3307 shop");
    // The old session id was dropped with the new login.
    const auto stale = get_raw(http, host, "/index.php", cookie);
    CHECK(stale.substr(stale.find("\r\n\r\n") + 4) == "signon - - - - -");

    // Sign out: the session is gone and phpMyAdmin shows its own form.
    const std::string out = get_raw(http, host, "/floserver-signon.php?logout=1", cookie2);
    CHECK(out.starts_with("HTTP/1.1 303"));
    CHECK(header_of(out, "Location") == "./index.php?route=/");
    INFO(out);
    CHECK(out.find("Set-Cookie: FloServerSignon_11_4=deleted") != std::string::npos);
    const auto after = get_raw(http, host, "/index.php", cookie2);
    CHECK(after.substr(after.find("\r\n\r\n") + 4) == "signon - - - - -");

    // A project called phpmyadmin keeps the address; phpMyAdmin says why it isn't served.
    const fs::path other = tmp.path() / "pma-project";
    test_util::write_file(other / "index.html", "the project");
    fs::permissions(other, fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);
    fs::permissions(other / "index.html", fs::perms::others_read, fs::perm_options::add, ec);
    {
        AppConfig with;
        const Project p{"phpmyadmin", other, true, false, nlohmann::json::object()};
        with.projects.push_back(p);
        REQUIRE(save_app_config(app_config_file(data), with, error));
    }
    const nlohmann::json status = web.reload();
    const nlohmann::json& served = status.at("phpmyadmin");
    CHECK(served.at("state").get<std::string>() == "problem");
    CHECK(served.at("name_taken").get<bool>());
    CHECK_FALSE(served.contains("address"));
    CHECK(eventually([&] { return get(http, host) == "200 the project"; }));
    web.stop();
}

TEST_CASE("Adminer with real nginx and php-cgi: FloServer's index.php, PostgreSQL only, one-click login (D35)") {
    const auto nginx = tool("FLOSERVER_TEST_NGINX", "/usr/sbin/nginx");
    const auto php = tool("FLOSERVER_TEST_PHP_CGI", "/usr/bin/php-cgi");
    if (!nginx || !php) {
        MESSAGE("nginx or php-cgi isn't installed here; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path data = tmp.path() / "data";
    install_test_nginx(data, *nginx);
    fake_runtime(data, "php", "8.3.6", "nts");
    fs::create_symlink(*php, runtimes_dir(data) / "php" / "8.3.6" / "php-cgi");
    // A fake Adminer: it makes FloServer's adminer_object() and prints what it was handed.
    fake_runtime(data, "adminer", "5.4.1", "");
    const fs::path install = runtimes_dir(data) / "adminer" / "5.4.1";
    test_util::write_file(install / "adminer-5.4.1.php", R"PHP(<?php
namespace Adminer;
class Adminer { public function name() { return 'base'; } }
$a = \adminer_object();
$auth = $_POST['auth'] ?? null;
echo $a->name(), ' ', $_SERVER['REQUEST_METHOD'], ' ', $auth === null ? '-' : json_encode($auth), ' ',
    $_COOKIE['adminer_lang'] ?? '-', ' ', json_encode($_GET);
)PHP");
    std::error_code ec;
    fs::permissions(tmp.path(), fs::perms::others_read | fs::perms::others_exec, fs::perm_options::add, ec);

    const AppConfig app;
    std::string error;
    REQUIRE(save_app_config(app_config_file(data), app, error));
    const auto ports = pick_web_ports([](Port p) { return p > 1024 && can_listen_on_loopback(p); });
    REQUIRE(ports);
    CertStore certs(data);
    WebServiceConfig config;
    config.first_app_internal_port = test_util::app_port_base();
    config.data_dir = data;
    config.fixed_ports = WebPorts{static_cast<Port>(ports->http + 24000), static_cast<Port>(ports->https + 24000), true};
    config.reload_every = 1s;
    WebService web(config, certs);
    web.start();
    const Port http = config.fixed_ports->http;
    const std::string host = "adminer.localhost";
    REQUIRE(eventually([&] {
        const nlohmann::json s = web.status().at("adminer");
        return s.is_object() && s.contains("address") &&
               s.at("address").get<std::string>() == "http://adminer.localhost:" + std::to_string(http);
    }));
    CHECK(web.status().at("adminer").at("version").get<std::string>() == "5.4.1");

    const AdminerPaths paths = adminer_paths(data);
    test_util::write_file(paths.servers, adminer_servers_json({5432}));
    const auto token_for = [&](Port port, std::optional<std::string> db) {
        AdminerLogin l;
        l.user = db ? *db : "postgres";
        l.password = db ? "shop-pass" : "pg-pass";
        l.port = port;
        l.database = std::move(db);
        std::string e;
        auto token = create_adminer_token(paths.tokens, l, std::chrono::system_clock::now(), e);
        REQUIRE_MESSAGE(token, e);
        return *token;
    };

    // Opened directly: Adminer itself (its own login form), through FloServer's index.php.
    CHECK(eventually([&] { return get(http, host, "/") == "200 Adminer GET - - []"; }));
    CHECK(get(http, host, "/index.php?pgsql=127.0.0.1%3A5432&username=shop") ==
          "200 Adminer GET - - {\"pgsql\":\"127.0.0.1:5432\",\"username\":\"shop\"}");
    // Nothing else is served: not the install, not FloServer's files.
    CHECK(get(http, host, "/adminer-5.4.1.php").starts_with("404 "));
    CHECK(get(http, host, "/servers.json").starts_with("404 "));
    CHECK(get(http, host, "/tokens/").starts_with("404 "));

    // A token signs in once: Adminer's own login, filled in, with the language.
    const std::string token = token_for(5432, std::string("shop"));
    const std::string reply = get_raw(http, host, "/?floserver_token=" + token + "&lang=ar");
    CHECK(reply.starts_with("HTTP/1.1 200"));
    CHECK(reply.substr(reply.find("\r\n\r\n") + 4) ==
          "Adminer POST {\"driver\":\"pgsql\",\"server\":\"127.0.0.1:5432\",\"username\":\"shop\","
          "\"password\":\"shop-pass\",\"db\":\"shop\",\"permanent\":\"\"} ar []");
    CHECK(header_of(reply, "Set-Cookie").starts_with("adminer_lang=ar"));
    CHECK(fs::is_empty(paths.tokens));  // claimed and deleted

    const auto refused = [&](const std::string& path, const std::string& why) {
        const std::string r = get(http, host, path);
        INFO(path << " -> " << r);
        return r.starts_with("403 ") && r.find(why) != std::string::npos;
    };
    // Used, malformed, or for a server that isn't FloServer's: refused.
    CHECK(refused("/?floserver_token=" + token, "expired or was already used"));
    CHECK(refused("/?floserver_token=" + std::string(64, 'g'), "expired or was already used"));
    CHECK(refused("/?floserver_token[]=x", "expired or was already used"));
    CHECK(refused("/?floserver_token=" + token_for(5999, std::nullopt), "expired or was already used"));
    // The superuser's token: no database.
    const std::string root = get_raw(http, host, "/?floserver_token=" + token_for(5432, std::nullopt) + "&lang=xx");
    CHECK(root.substr(root.find("\r\n\r\n") + 4) ==
          "Adminer POST {\"driver\":\"pgsql\",\"server\":\"127.0.0.1:5432\",\"username\":\"postgres\","
          "\"password\":\"pg-pass\",\"db\":\"\",\"permanent\":\"\"} - []");
    // PostgreSQL only, FloServer's servers only.
    CHECK(refused("/?server=127.0.0.1%3A3306&username=root", "PostgreSQL"));
    CHECK(refused("/?sqlite=&username=x", "PostgreSQL"));
    CHECK(refused("/?pgsql=10.0.0.5%3A5432&username=x", "one of FloServer"));
    CHECK(refused("/?pgsql=127.0.0.1%3A5999&username=x", "one of FloServer"));
    const std::string other = get_raw(http, host, "/", "", "POST",
                                      "auth%5Bdriver%5D=pgsql&auth%5Bserver%5D=10.0.0.5%3A5432&auth%5Busername%5D=x"
                                      "&auth%5Bpassword%5D=y");
    CHECK(other.starts_with("HTTP/1.1 403"));
    const std::string mysql = get_raw(http, host, "/", "", "POST",
                                      "auth%5Bdriver%5D=server&auth%5Bserver%5D=127.0.0.1%3A5432&auth%5Busername%5D=x"
                                      "&auth%5Bpassword%5D=y");
    CHECK(mysql.starts_with("HTTP/1.1 403"));
    const std::string ours = get_raw(http, host, "/", "", "POST",
                                     "auth%5Bdriver%5D=pgsql&auth%5Bserver%5D=127.0.0.1%3A5432&auth%5Busername%5D=x"
                                     "&auth%5Bpassword%5D=y");
    CHECK(ours.starts_with("HTTP/1.1 200"));

    // A project called adminer keeps the address; Adminer says why it isn't served.
    {
        AppConfig with;
        const fs::path dir = tmp.path() / "adminer-project";
        fs::create_directories(dir);
        with.projects.push_back(Project{"adminer", dir, false, false, nlohmann::json::object()});
        REQUIRE(save_app_config(app_config_file(data), with, error));
    }
    const nlohmann::json status = web.reload();
    REQUIRE(status.at("adminer").is_object());
    CHECK(status.at("adminer").at("state").get<std::string>() == "problem");
    CHECK(status.at("adminer").at("name_taken").get<bool>());
    web.stop();
}

#endif
