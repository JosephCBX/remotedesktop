#include "lantern/app.hpp"
#include <atomic>
#include <csignal>
#include <fstream>
#include <iostream>
#include <stdexcept>
#ifdef __APPLE__
#include "lantern/macos.hpp"
#include <cstdlib>
#include <filesystem>
#include <mach-o/dyld.h>

static void configure_bundled_media() {
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0)
        return;
    auto contents = std::filesystem::canonical(path.c_str()).parent_path().parent_path();
    auto plugins = contents / "PlugIns";
    if (!std::filesystem::is_directory(plugins)) {
        setenv("GST_PLUGIN_SYSTEM_PATH_1_0", LANTERN_GST_PLUGINS_DIR, 0);
        return;
    }
    setenv("GST_PLUGIN_SYSTEM_PATH_1_0", plugins.c_str(), 1);
    unsetenv("GST_PLUGIN_PATH");
    unsetenv("GST_PLUGIN_PATH_1_0");
    setenv("GST_PLUGIN_SCANNER", (contents / "Helpers" / "gst-plugin-scanner").c_str(), 1);
}
#endif

static std::atomic<bool> quit = false;
int main(int argc, char** argv) {
    using namespace lantern;
    try {
#ifdef __APPLE__
        configure_bundled_media();
#endif
        gst_init(nullptr, nullptr);
        network_init();
        if (argc == 1)
            return native_app();
        Config c;
        std::string mode, ip, pair, output = "lantern-benchmark";
        int seconds = 10;
        uint16_t port = 47990;
        bool live_capture = false;
        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            auto value = [&]() {
                if (++i >= argc)
                    throw std::runtime_error("Missing value for " + a);
                return std::string(argv[i]);
            };
            if (a == "--capabilities") {
                std::cout << Media::capabilities();
                return 0;
            } else if (a == "--self-test")
                return self_test();
            else if (a == "--self-test-pairing-storage")
                return pairing_storage_test();
            else if (a == "--discover") {
                for (const auto& h : discover())
                    std::cout << h.ip << ':' << h.port << " " << h.name << '\n';
                return 0;
            } else if (a == "--host")
                mode = "host";
            else if (a == "--connect") {
                mode = "client";
                ip = value();
            } else if (a == "--benchmark")
                mode = "benchmark";
            else if (a == "--pair-file") {
                std::ifstream file(value());
                if (!std::getline(file, pair))
                    throw std::runtime_error("Cannot read pairing file");
                if (!pair.empty() && pair.back() == '\r')
                    pair.pop_back();
            } else if (a == "--pair-code")
                pair = value();
            else if (a == "--fps")
                c.fps = std::stoi(value());
            else if (a == "--bitrate")
                c.bitrate = std::stoi(value());
            else if (a == "--codec")
                c.codec = value();
            else if (a == "--encoder")
                c.encoder = value();
            else if (a == "--preset")
                c.preset = value();
            else if (a == "--monitor")
                c.monitor = std::stoi(value());
            else if (a == "--jitter")
                c.jitter_ms = std::stoi(value());
            else if (a == "--seconds")
                seconds = std::stoi(value());
            else if (a == "--output")
                output = value();
            else if (a == "--port") {
                auto p = std::stoi(value());
                if (p < 1024 || p > 65535)
                    throw std::runtime_error("Port must be 1024..65535");
                port = uint16_t(p);
            } else if (a == "--resolution") {
                auto r = value();
                if (r == "native") {
                    c.width = c.height = 0;
                } else {
                    auto p = r.find('x');
                    if (p == std::string::npos)
                        throw std::runtime_error("Use WIDTHxHEIGHT");
                    c.width = std::stoi(r.substr(0, p));
                    c.height = std::stoi(r.substr(p + 1));
                }
            } else if (a == "--no-audio")
                c.audio = false;
            else if (a == "--auto-bitrate")
                c.automatic = true;
            else if (a == "--test-pattern")
                c.test = true;
            else if (a == "--live-capture")
                live_capture = true;
            else if (a == "--desktop")
                c.gaming = false;
            else if (a == "--help") {
                std::cout << "Lantern native LAN streaming\nNo arguments: native interface\n--host "
                             "| --connect IPV4 --pair-file FILE | --benchmark\n--capabilities | "
                             "--discover | --self-test\n--resolution WIDTHxHEIGHT|native --fps "
                             "30|60|90|120|144|165|180|240\n--bitrate 5000..500000 (kbit/s) "
                             "--codec h264|h265|av1\n--encoder auto|nv|amf|qsv --preset p1|p4 "
                             "--monitor INDEX\n--no-audio --desktop --test-pattern --jitter 0..30 "
                             "--port PORT\n--seconds N --output PREFIX (benchmark/CSV)\n";
                return 0;
            } else
                throw std::runtime_error("Unknown argument: " + a);
        }
        c.validate();
        if (seconds < 1 || seconds > 3600)
            throw std::runtime_error("Duration must be 1..3600 seconds");
        if (mode == "benchmark") {
            c.test = !live_capture;
            return benchmark(c, seconds, output);
        }
        if (mode.empty())
            throw std::runtime_error("Choose --host or --connect; see --help");
        if (mode == "client" && pair.size() != 129)
            throw std::runtime_error("A pairing code from the host is required");
        Hooks hooks;
        hooks.headless = true;
#ifdef __APPLE__
        if (mode == "host")
            hooks.inject = mac_host_input(c, true);
#else
        hooks.inject = native_inject;
#endif
        Events events;
        events.status = [](const auto& s) { std::cout << s << std::endl; };
        events.pairing = [](const auto& s) {
            std::cout << "PAIRING CODE (private): " << s << std::endl;
        };
        events.statistics = [](const auto& s) { std::cout << s << std::endl; };
        Engine engine(hooks, events, output + "-session.csv");
        std::signal(SIGINT, [](int) { quit = true; });
        std::signal(SIGTERM, [](int) { quit = true; });
        if (mode == "host")
            engine.host(c, port);
        else
            engine.connect(ip, pair, c, port);
        while (!quit)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        engine.stop();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Lantern: " << e.what() << '\n';
        return 1;
    }
}
