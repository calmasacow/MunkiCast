// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "source_worker.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <lcore/log.hpp>
#include <semaphore>
#ifndef _WIN32
#include <sys/wait.h>
#else
#include <QCoreApplication>
#endif

namespace {
std::counting_semaphore<2> preload_slots{2};
std::atomic<int> priority_pending{0};

bool reserve_priority(const ldoc::Source& source, bool active) {
    const auto it = source.settings.find("restartOnActivate");
    const auto* restart = it == source.settings.end() ? nullptr : std::get_if<bool>(&it->second);
    const bool priority = !active &&
                          (source.type == "source.media" || source.type == "source.playlist") &&
                          restart && !*restart;
    if (priority)
        priority_pending.fetch_add(1);
    return priority;
}

struct PriorityReady {
    bool pending;

    void release() {
        if (pending) {
            priority_pending.fetch_sub(1);
            pending = false;
        }
    }

    ~PriorityReady() { release(); }
};

struct PreloadSlot {
    bool held = false;

    void release() {
        if (held) {
            preload_slots.release();
            held = false;
        }
    }

    ~PreloadSlot() { release(); }
};
} // namespace

SourceWorker::SourceWorker(const ldoc::Source& source, Callback callback,
                           std::function<void(std::span<const float>)> audio, bool initial_active)
    : active_(initial_active), priority_(reserve_priority(source, initial_active)),
      thread_([this, source = source, callback = std::move(callback),
               audio = std::move(audio)](std::stop_token stop) mutable {
          PriorityReady priority{priority_};
          while (!stop.stop_requested()) {
#ifdef _WIN32
              std::optional<lipc::ChildProcess> child;
#else
              pid_t child = -1;
#endif
              const auto opened = std::chrono::steady_clock::now();
              bool first_frame = true;
              try {
                  PreloadSlot preload;
                  auto ends = lipc::Channel::pair();
                  if (!ends)
                      throw std::runtime_error(ends.error());
#ifdef _WIN32
                  const auto executable =
                      std::filesystem::path(QCoreApplication::applicationDirPath().toStdWString()) /
                      L"munkicast-source.exe";
#else
                  const auto executable = MUNKICAST_SOURCE_EXE;
#endif
                  auto spawned =
                      lcomp::spawn_renderer(executable, std::move(ends->second).take_socket());
                  if (!spawned)
                      throw std::runtime_error(spawned.error());
#ifdef _WIN32
                  child = std::move(*spawned);
                  ends->first.set_peer_process(child->id);
#else
                  child = *spawned;
#endif
                  lcomp::PreviewLink link(std::move(ends->first), true);
                  auto hello = link.take_hello(5000);
                  if (!hello)
                      throw std::runtime_error(hello.error());
                  // Kept across a restart of the child: a browser that died on air comes back
                  // with the fields it had.
                  if (auto next = take_source())
                      source = std::move(*next);
                  auto project = ldoc::make_default_project("Source worker");
                  project.sources = {source};
                  bool active = active_.load();
                  bool allow_player = active;
                  bool needs_player = false;
                  project.sources.front().settings["worker.allowPlayer"] = allow_player;
                  auto restart = restart_.load();
                  project.sources.front().settings["worker.restart"] = restart;
                  project.sources.front().settings["worker.active"] = active;
                  auto sent = link.send_project(project);
                  if (!sent)
                      throw std::runtime_error(sent.error());
                  // Concurrent media opens probe codecs/devices before their first ack.
                  // Keep the shorter watchdog once configuration has completed.
                  auto next_refresh = std::chrono::steady_clock::now();
                  auto deadline = next_refresh + std::chrono::seconds(30);
                  auto preload_until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                  while (!stop.stop_requested()) {
                      if (std::chrono::steady_clock::now() >= preload_until) {
                          preload.release();
                          priority.release();
                      }
                      auto event = link.receive(100);
                      if (!event)
                          throw std::runtime_error(event.error());
                      if (!*event) {
                          if (std::chrono::steady_clock::now() > deadline)
                              throw std::runtime_error("source worker timed out");
                          continue;
                      }
                      auto& value = **event;
                      if (value.kind == lcomp::PreviewEvent::Kind::Capture &&
                          !value.capture.empty()) {
                          std::lock_guard lock(status_mu_);
                          status_ = value.capture.front();
                          if (!status_.error.empty() &&
                              (source.type == "source.v4l2" || source.type == "source.blackmagic" ||
                               source.type == "source.window" || source.type == "source.game"))
                              throw std::runtime_error(status_.error);
                      }
                      if (value.kind == lcomp::PreviewEvent::Kind::Pcm) {
                          preload.release();
                          priority.release();
                          if (audio)
                              audio(value.pcm.samples);
                      }
                      if (value.kind == lcomp::PreviewEvent::Kind::PeerGone)
                          throw std::runtime_error("source worker exited");
                      if (value.kind == lcomp::PreviewEvent::Kind::Fault)
                          throw std::runtime_error(value.fault);
                      if (value.kind == lcomp::PreviewEvent::Kind::Frame) {
                          // A worker defers QMediaPlayer construction until a startup slot is
                          // available.
                          needs_player = value.frame.status == lcomp::PictureStatus::NoProgram;
                          if (value.frame.status == lcomp::PictureStatus::Complete) {
                              preload.release();
                              priority.release();
                              if (first_frame && std::getenv("MUNKICAST_BENCHMARK"))
                                  lc::info("source ready {} in {:.1f} ms", source.name,
                                           std::chrono::duration<double, std::milli>(
                                               std::chrono::steady_clock::now() - opened)
                                               .count());
                              first_frame = false;
                              callback(
                                  std::make_shared<lcomp::PreviewFrame>(std::move(value.frame)));
                          } else
                              callback({});
                      }
                      if (value.kind == lcomp::PreviewEvent::Kind::Ack) {
                          // A page paints at 60 Hz. Asking for its pictures at nearly the same
                          // rate loses one whenever two land between questions.
                          const bool web = source.type == "source.browser" ||
                                           source.type == "source.graphic";
                          next_refresh = std::max(next_refresh +
                                                      std::chrono::milliseconds(web ? 4 : 16),
                                                  std::chrono::steady_clock::now());
                          std::this_thread::sleep_until(next_refresh);
                          const bool next_active = active_.load();
                          const bool old_allow_player = allow_player;
                          if (needs_player && !allow_player) {
                              if (next_active)
                                  allow_player = true;
                              else if ((priority_ || priority_pending.load() == 0) &&
                                       preload_slots.try_acquire()) {
                                  preload.held = true;
                                  allow_player = true;
                              }
                              if (allow_player)
                                  preload_until =
                                      std::chrono::steady_clock::now() + std::chrono::seconds(5);
                          }
                          auto next_source = take_source();
                          if (next_source) {
                              source = *next_source;
                              project.sources.front() = std::move(*next_source);
                          }
                          project.sources.front().settings["worker.allowPlayer"] = allow_player;
                          project.sources.front().settings["worker.active"] = next_active;
                          const auto next_restart = restart_.load();
                          project.sources.front().settings["worker.restart"] = next_restart;
                          auto refresh = !next_source && next_active == active && next_restart == restart &&
                                                 old_allow_player == allow_player
                                             ? link.refresh()
                                             : link.send_project(project);
                          restart = next_restart;
                          active = next_active;
                          if (!refresh)
                              throw std::runtime_error(refresh.error());
                          deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                      }
                  }
                  link.quit();
                  link.close();
              } catch (const std::exception& e) {
                  priority.release();
                  lc::warn("source {}: {}", source.name, e.what());
                  std::lock_guard lock(status_mu_);
                  status_ = {source.id, 0, 0, e.what()};
              }
              callback({});
#ifdef _WIN32
              if (child && !child->wait(500)) {
                  child->terminate();
                  child->wait(500);
              }
#else
              if (child > 0) {
                  int status = 0;
                  bool reaped = false;
                  for (int i = 0; i < 50; ++i) {
                      if (::waitpid(child, &status, WNOHANG) != 0) {
                          reaped = true;
                          break;
                      }
                      std::this_thread::sleep_for(std::chrono::milliseconds(10));
                  }
                  if (!reaped) {
                      ::kill(child, SIGKILL);
                      while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
                      }
                  }
              }
#endif
              for (int i = 0; i < 30 && !stop.stop_requested(); ++i)
                  std::this_thread::sleep_for(std::chrono::milliseconds(100));
          }
      }) {
}

SourceWorker::~SourceWorker() = default;
