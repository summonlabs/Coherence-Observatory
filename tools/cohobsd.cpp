// Coherence Observatory 1.0.0
// Copyright 2026 Summon Software Labs.
// Apache License 2.0 -- see LICENSE.
//
// cohobsd -- the Coherence Observatory coordinator daemon.
//
// Runs the authoritative observatory in its own operating-system process,
// serves real framed TCP transport, and optionally hosts in-process
// collectors.  It prints the bound endpoint on stdout so that supervisors and
// tests can discover an ephemeral port.

#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "coherence/backend.hpp"
#include "coherence/backends/cpu_os.hpp"
#include "coherence/backends/imported_trace.hpp"
#include "coherence/backends/nvidia.hpp"
#include "coherence/backends/synthetic.hpp"
#include "coherence/coordinator.hpp"
#include "coherence/version.hpp"

namespace {

#if defined(_WIN32)
std::atomic<bool> g_stop{false};
std::atomic<bool> g_stopped{false};

BOOL WINAPI console_handler(DWORD signal) {
  if (signal == CTRL_C_EVENT || signal == CTRL_BREAK_EVENT) {
    g_stop.store(true);
    return TRUE;
  }
  if (signal == CTRL_CLOSE_EVENT || signal == CTRL_SHUTDOWN_EVENT || signal == CTRL_LOGOFF_EVENT) {
    // The process ends as soon as this returns, so the state is saved first.
    g_stop.store(true);
    while (!g_stopped.load()) {
      Sleep(10);
    }
    return TRUE;
  }
  return FALSE;
}
#else
std::atomic<bool> g_stop{false};

void console_handler(int) { g_stop.store(true); }
#endif

/// Opens a file for writing without MSVC deprecation warnings.
std::FILE* open_for_write(const std::string& path) {
  std::FILE* file = nullptr;
#if defined(_WIN32)
  if (fopen_s(&file, path.c_str(), "wb") != 0) {
    file = nullptr;
  }
#else
  file = std::fopen(path.c_str(), "wb");
#endif
  return file;
}

/// Reads a whole unsigned number, decimal or 0x hexadecimal.
bool parse_number(const std::string& text, std::uint64_t max, std::uint64_t* value) {
  const bool hexadecimal = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
  const char* begin = text.data() + (hexadecimal ? 2 : 0);
  const char* end = text.data() + text.size();
  std::uint64_t parsed = 0;
  const auto [stop, error] = std::from_chars(begin, end, parsed, hexadecimal ? 16 : 10);
  if (error != std::errc() || stop != end || parsed > max) {
    return false;
  }
  *value = parsed;
  return true;
}

/// Reads a whole non-negative number of seconds.
bool parse_seconds(const std::string& text, double* value) {
  double parsed = 0.0;
  const auto [stop, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (error != std::errc() || stop != text.data() + text.size() || !(parsed >= 0.0) ||
      parsed > 1.0e9) {
    return false;
  }
  *value = parsed;
  return true;
}

/// Writes a small file whole: a reader that waits for it to appear never sees
/// it half written.
bool write_whole_file(const std::string& path, const std::string& text) {
  const std::string temporary = path + ".tmp";
  std::FILE* file = open_for_write(temporary);
  if (file == nullptr) {
    return false;
  }
  const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
  const bool closed = std::fclose(file) == 0;
  std::error_code error;
  if (written && closed) {
    std::filesystem::rename(temporary, path, error);
    // A virus scanner may hold a new file for a moment.
    for (int tries = 0; error && tries < 100; ++tries) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      std::filesystem::rename(temporary, path, error);
    }
  }
  if (!written || !closed || error) {
    std::filesystem::remove(temporary, error);
    return false;
  }
  return true;
}

/// Provenance of the publisher that hosts the collectors.  It is what they all
/// share; a mixture claims neither REAL nor SYNTHETIC.
sol::coherence::Provenance host_provenance(const std::vector<std::string>& collectors,
                                           bool trace) {
  bool synthetic = false;
  bool real = false;
  for (const std::string& name : collectors) {
    (name == "synthetic" ? synthetic : real) = true;
  }
  if (synthetic && !real && !trace) {
    return sol::coherence::Provenance::SyntheticBackend;
  }
  if (real && !synthetic && !trace) {
    return sol::coherence::Provenance::ApplicationInstrumentation;
  }
  return synthetic || real ? sol::coherence::Provenance::Unknown
                           : sol::coherence::Provenance::ImportedTrace;
}

void print_usage() {
  std::cout <<
      "cohobsd " << sol::coherence::library_version_string() << " -- coherence coordinator\n"
      "\n"
      "usage: cohobsd [options]\n"
      "  --host <address>        bind address (default 127.0.0.1)\n"
      "  --port <port>           listen port; 0 selects an ephemeral port\n"
      "  --state <file>          durable state file\n"
      "  --no-load               do not load an existing state file\n"
      "  --no-save               do not save on shutdown\n"
      "  --collect synthetic     host the synthetic collector in process\n"
      "  --collect cpu-os        host the real CPU/OS discovery collector\n"
      "  --collect nvidia        host the NVIDIA discovery collector\n"
      "  --cpu-workload          run the real CPU workload in the CPU/OS collector\n"
      "  --gpu-workload          run the real CUDA memory workload\n"
      "  --trace <file>          import a trace file at startup\n"
      "  --seed <value>          deterministic collector seed\n"
      "  --endpoint-file <file>  write the bound endpoint to a file once listening\n"
      "  --run-seconds <value>   exit after this many seconds (0 = run until stopped)\n";
}

}  // namespace

int main(int argc, char** argv) {
  sol::coherence::CoordinatorOptions options;
  std::vector<std::string> collectors;
  std::string trace_path;
  std::uint64_t seed = 0x5EEDC0FFEEull;
  std::string endpoint_file;
  double run_seconds = 0.0;
  bool cpu_workload = false;
  bool gpu_workload = false;

  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    bool valid = true;
    auto next = [&i, &valid, argc, argv]() -> std::string {
      if (i + 1 >= argc) {
        valid = false;
        return std::string();
      }
      return std::string(argv[++i]);
    };
    auto number = [&next, &valid](std::uint64_t max) {
      std::uint64_t value = 0;
      valid = parse_number(next(), max, &value) && valid;
      return value;
    };
    if (argument == "--help" || argument == "-h") {
      print_usage();
      return 0;
    } else if (argument == "--version") {
      std::cout << sol::coherence::library_version_string() << " " << sol::coherence::build_identity()
                << "\n";
      return 0;
    } else if (argument == "--host") {
      options.bind_host = next();
    } else if (argument == "--port") {
      options.port = static_cast<std::uint16_t>(number(65535));
    } else if (argument == "--state") {
      options.state_path = next();
    } else if (argument == "--no-load") {
      options.load_on_start = false;
    } else if (argument == "--no-save") {
      options.save_on_shutdown = false;
    } else if (argument == "--collect") {
      collectors.push_back(next());
      valid = valid && (collectors.back() == "synthetic" || collectors.back() == "cpu-os" ||
                        collectors.back() == "nvidia");
    } else if (argument == "--trace") {
      trace_path = next();
    } else if (argument == "--endpoint-file") {
      endpoint_file = next();
    } else if (argument == "--seed") {
      seed = number(~0ull);
    } else if (argument == "--run-seconds") {
      valid = parse_seconds(next(), &run_seconds) && valid;
    } else if (argument == "--cpu-workload") {
      cpu_workload = true;
    } else if (argument == "--gpu-workload") {
      gpu_workload = true;
    } else {
      std::cerr << "error: unknown option '" << argument << "'\n";
      print_usage();
      return 2;
    }
    if (!valid) {
      std::cerr << "error: missing or invalid value for " << argument << "\n";
      return 2;
    }
  }

  sol::coherence::CoordinatorServer server(options);
  const sol::coherence::Status started = server.start();
  if (!started.ok()) {
    std::cerr << "error: " << started.describe() << "\n";
    return 3;
  }

  std::cout << "listening " << options.bind_host << ":" << server.port() << std::endl;

  std::unique_ptr<sol::coherence::LocalPublisherHost> host;
  sol::coherence::CollectorRunner runner;
  if (!collectors.empty() || !trace_path.empty()) {
    sol::coherence::PublisherRegistration registration;
    registration.id = sol::coherence::PublisherId{"pub.host.local"};
    registration.boot = sol::coherence::make_publisher_boot_id();
    registration.observer = sol::coherence::ObserverId{"observer.local"};
    registration.node = sol::coherence::NodeId{"node.local"};
    registration.display_name = "in-process collector host";
    registration.provenance = host_provenance(collectors, !trace_path.empty());
    host = std::make_unique<sol::coherence::LocalPublisherHost>(server.observatory(), registration);
    const sol::coherence::Status host_started = host->start();
    if (!host_started.ok()) {
      std::cerr << "error: " << host_started.describe() << "\n";
      server.stop();
      return 3;
    }
    for (const std::string& name : collectors) {
      if (name == "synthetic") {
        sol::coherence::SyntheticConfig config =
            sol::coherence::make_preset_config(sol::coherence::SyntheticPreset::PingPong, seed);
        config.publish_counters = true;
        config.observation_budget = 512;
        runner.add(std::make_shared<sol::coherence::SyntheticBackend>(config));
      } else if (name == "cpu-os") {
        sol::coherence::CpuOsConfig config;
        config.run_workload = cpu_workload;
        runner.add(std::make_shared<sol::coherence::CpuOsBackend>(config));
      } else if (name == "nvidia") {
        sol::coherence::NvidiaConfig config;
        config.run_workload = gpu_workload;
        runner.add(std::make_shared<sol::coherence::NvidiaBackend>(config));
      } else {
        std::cerr << "error: unknown collector '" << name << "'\n";
        server.stop();
        return 2;
      }
    }
    if (!trace_path.empty()) {
      sol::coherence::TraceImportConfig config;
      config.path = trace_path;
      runner.add(std::make_shared<sol::coherence::ImportedTraceBackend>(config));
    }
    const sol::coherence::Status runner_started = runner.start(host.get(), host.get(), seed);
    if (!runner_started.ok()) {
      std::cerr << "error: " << runner_started.describe() << "\n";
      server.stop();
      return 3;
    }
  }

  // Written last: whoever waits for this file finds the collectors registered.
  if (!endpoint_file.empty() &&
      !write_whole_file(endpoint_file,
                        options.bind_host + ":" + std::to_string(server.port()) + "\n")) {
    std::cerr << "error: cannot write endpoint file '" << endpoint_file << "'\n";
    runner.stop();
    server.stop();
    return 3;
  }

#if defined(_WIN32)
  SetConsoleCtrlHandler(console_handler, TRUE);
#else
  std::signal(SIGINT, console_handler);
  std::signal(SIGTERM, console_handler);
#endif

  const auto begin = std::chrono::steady_clock::now();
  while (!g_stop.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (run_seconds > 0.0) {
      const double elapsed =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
      if (elapsed >= run_seconds) {
        break;
      }
    }
  }

  runner.stop();
  const sol::coherence::Status stopped = server.stop();
#if defined(_WIN32)
  g_stopped.store(true);
#endif
  std::cout << "stopped" << std::endl;
  if (!stopped.ok()) {
    std::cerr << "error: " << stopped.describe() << "\n";
    return 4;
  }
  return 0;
}