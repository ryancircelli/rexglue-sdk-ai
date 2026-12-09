// SPDX-License-Identifier: 0BSD
/**
 * @file        base/collapsing_file_sink.h
 * @brief       The log file sink: one capped file per session, runs of identical lines collapsed
 *
 * Hand-ported from the bo2-360-nx fork (core/copyable_file_sink.h) without the Switch-only deferred
 * writer and CopyTo. Header-only so a test can use it alone.
 */

#pragma once

#include <memory>
#include <mutex>
#include <string>

#include <spdlog/sinks/base_sink.h>

#include "base/capped_file_sink.h"
#include "base/log_repeat_collapser.h"

namespace rex {

class CollapsingFileSink final : public spdlog::sinks::base_sink<std::mutex> {
 public:
  /** Throws spdlog::spdlog_ex when the file cannot be opened. cap_bytes: see capped_file_sink.h. */
  CollapsingFileSink(std::string path, size_t cap_bytes)
      : inner_(std::make_unique<CappedFileSink>(std::move(path), cap_bytes)) {}

  ~CollapsingFileSink() override {
    std::lock_guard<std::mutex> lock(mutex_);
    EmitRepeats(true);
  }

 protected:
  void sink_it_(const spdlog::details::log_msg& msg) override {
    const auto verdict = collapser_.OnLine(
        std::string_view(msg.logger_name.data(), msg.logger_name.size()), int(msg.level),
        std::string_view(msg.payload.data(), msg.payload.size()), LogRepeatCollapser::Clock::now());
    if (verdict.summary > 0) {
      EmitSummary(verdict.summary, !verdict.write);
    }
    if (verdict.write) {
      inner_->log(msg);
    }
  }
  void flush_() override {
    EmitRepeats(true);
    inner_->flush();
  }
  void set_pattern_(const std::string& pattern) override { inner_->set_pattern(pattern); }
  void set_formatter_(std::unique_ptr<spdlog::formatter> formatter) override {
    inner_->set_formatter(std::move(formatter));
  }

 private:
  void EmitSummary(uint64_t n, bool current) {
    const std::string text = LogRepeatCollapser::SummaryText(n);
    inner_->log(spdlog::details::log_msg(
        spdlog::source_loc{}, collapser_.SummaryName(!current),
        spdlog::level::level_enum(collapser_.SummaryLevel(!current)), text));
  }
  void EmitRepeats(bool force) {
    if (const uint64_t n = collapser_.TakePending(LogRepeatCollapser::Clock::now(), force)) {
      EmitSummary(n, true);
    }
  }

  std::unique_ptr<CappedFileSink> inner_;
  LogRepeatCollapser collapser_;
};

}  // namespace rex
