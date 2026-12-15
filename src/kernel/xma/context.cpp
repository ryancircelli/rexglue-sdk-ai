/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

/*
 * Derived from https://github.com/koolkdev/libertyv/blob/master/libav_wrapper/xma2dec.c
 */

#include <algorithm>
#include <cmath>
#include <cstring>

#include "kernel/xma/context.h"
#include "kernel/xma/decoder.h"
#include "kernel/xma/packet.h"
#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/memory/stream.h>
#include <rex/platform/sync.h>

#include <simde/x86/ssse3.h>

extern "C" {
#include "libavcodec/avcodec.h"
#include "libavutil/error.h"
}  // extern "C"

namespace rex::kernel {

namespace {
// FFmpeg's wmapro/xmaframes decoder does not declare FF_CODEC_CAP_INIT_THREADSAFE and populates
// shared static VLC tables during codec init. Serialize cold open/close across pool workers.
std::mutex g_xma_codec_init_mutex;

inline u32 PeekBits15(const u8* buf, size_t bit_offset) {
  const size_t byte_off = bit_offset >> 3;
  const u32 shift = static_cast<u32>(bit_offset & 7u);
  if (shift <= 1u) {
    const u32 word = (u32{buf[byte_off]} << 8) | u32{buf[byte_off + 1]};
    return (word >> (1u - shift)) & 0x7FFFu;
  }
  const u32 word = (u32{buf[byte_off]} << 16) | (u32{buf[byte_off + 1]} << 8) |
                   u32{buf[byte_off + 2]};
  return (word >> (9u - shift)) & 0x7FFFu;
}

inline u32 PeekBit1(const u8* buf, size_t bit_offset) {
  return (buf[bit_offset >> 3] >> (7u - (bit_offset & 7u))) & 1u;
}

inline u32 CopyBitsToXmaFrame(u8* dst, size_t dst_capacity, const u8* src, size_t src_bit_offset,
                              u32 num_bits) {
  const size_t byte_off = src_bit_offset >> 3;
  const u32 bit_off = static_cast<u32>(src_bit_offset & 7u);
  if (num_bits == 0) {
    return bit_off;
  }
  const size_t total_bits = size_t{bit_off} + num_bits;
  const size_t nbytes = (total_bits + 7u) >> 3;
  REX_ASSERT(nbytes <= dst_capacity);
  std::memcpy(dst, src + byte_off, nbytes);
  if (bit_off) {
    dst[0] &= static_cast<u8>(0xFFu >> bit_off);
  }
  const u32 end_pad = static_cast<u32>((nbytes << 3) - total_bits);
  if (end_pad) {
    dst[nbytes - 1] &= static_cast<u8>(0xFFu << end_pad);
  }
  const size_t zero_pad = std::min<size_t>(AV_INPUT_BUFFER_PADDING_SIZE, dst_capacity - nbytes);
  if (zero_pad) {
    std::memset(dst + nbytes, 0, zero_pad);
  }
  return bit_off;
}
}  // namespace

const u32 XMAContext::kBitsPerPacketHeader;
const u32 XMAContext::kOutputMaxSizeBytes;

XMAContext::XMAContext() = default;

XMAContext::~XMAContext() {
  if (av_packet_) {
    av_packet_free(&av_packet_);
  }
  if (av_context_) {
    std::lock_guard<std::mutex> init_lock(g_xma_codec_init_mutex);
    avcodec_free_context(&av_context_);
  }
  if (av_frame_) {
    av_frame_free(&av_frame_);
  }
}

int XMAContext::Setup(u32 id, kernel::GuestAddressSpace* memory, u32 guest_ptr) {
  id_ = id;
  memory_ = memory;
  guest_ptr_ = guest_ptr;
  context_host_ptr_ = memory_->TranslateVirtual(guest_ptr_);
  raw_frame_ptr_ = raw_frame_.data();
  carry_frame_ptr_ = carry_frame_.data();

  av_packet_ = av_packet_alloc();
  REX_ASSERT(av_packet_ != nullptr);
  // FFmpeg only checks buf != nullptr in av_packet_ref() to reuse av_packet_->data without copying.
  av_packet_->buf = av_buffer_alloc(64);

  av_codec_ = avcodec_find_decoder(AV_CODEC_ID_XMAFRAMES);
  if (!av_codec_) {
    REXAPU_FAIL(1, "XMAContext {}: Codec not found", id);
  }

  av_context_ = avcodec_alloc_context3(av_codec_);
  if (!av_context_) {
    REXAPU_FAIL(1, "XMAContext {}: Couldn't allocate context", id);
  }

  av_context_->channels = 0;
  av_context_->sample_rate = 0;

  av_frame_ = av_frame_alloc();
  if (!av_frame_) {
    REXAPU_FAIL(1, "XMAContext {}: Couldn't allocate frame", id);
  }

  return 0;
}

bool XMAContext::Work() {
  if (!IsAllocated() || !IsEnabled()) {
    return false;
  }

  std::lock_guard<std::mutex> lock(lock_);
  // Another thread (worker, or a lock/clear/block on a pending kick) may have taken this kick. The
  // exchange claims it, so a lock-free Enable() landing during this pass stays set for the next one.
  if (!IsAllocated() || !is_enabled_.exchange(false, std::memory_order_acq_rel)) {
    return false;
  }

  u8* context_ptr = context_host_ptr_ ? context_host_ptr_
                                      : GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  XMA_CONTEXT_DATA data(context_ptr);
  const XMA_CONTEXT_DATA initial_data = data;

  // A read offset this decoder did not store means the game set a decode position, so drop what
  // is left of the frame it was decoding (xenia-canary a4ef31cdf).
  if (data.input_buffer_read_offset != last_stored_read_offset_) {
    current_frame_remaining_subframes_ = 0;
    end_of_input_pending_ = false;
  }

  if ((data.input_buffer_0_valid && data.input_buffer_1_valid) ||
      (data.input_buffer_0_ptr != 0 && data.input_buffer_0_packet_count > 0 &&
       data.input_buffer_1_ptr != 0 && data.input_buffer_1_packet_count > 0)) {
    double_buffered_ = true;
  }

  if (data.IsAnyInputBufferValid()) {
    end_of_input_pending_ = false;
  }

  if (!data.output_buffer_valid) {
    return true;
  }

  memory::RingBuffer output_rb = PrepareOutputRingBuffer(&data);

  if (data.IsConsumeOnlyContext()) {
    if (current_frame_remaining_subframes_ == 0) {
      return true;
    }
    Consume(&output_rb, &data);
    data.output_buffer_write_offset = output_rb.GetWriteOffset() / kOutputBytesPerBlock;
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  const u32 subframe_decode_count_min = std::max(static_cast<u32>(1), data.subframe_decode_count);
  // Re-read each pass: Decode() clears output_buffer_padding once it has skipped a decode
  // position's leading subframes.
  const auto minimum_subframe_decode_count = [&]() {
    return static_cast<i32>(subframe_decode_count_min) + static_cast<i32>(data.output_buffer_padding);
  };

  if (minimum_subframe_decode_count() > remaining_subframe_blocks_in_output_buffer_) {
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  bool wrote_any = false;
  while (remaining_subframe_blocks_in_output_buffer_ >= minimum_subframe_decode_count()) {
    const u32 previous_offset = data.input_buffer_read_offset;
    const u32 previous_buffer = data.current_buffer;
    const bool had_input = data.IsAnyInputBufferValid();
    const bool decode_ran = (current_frame_remaining_subframes_ == 0);
    Decode(&data);
    if (had_input && !data.IsAnyInputBufferValid()) {
      end_of_input_pending_ = carry_valid_;
    }
    if (!data.IsAnyInputBufferValid() && current_frame_remaining_subframes_ == 0 &&
        end_of_input_pending_ && carry_valid_) {
      FlushCarryFrame(&data);
    }
    // No frame and no input movement: Decode waits for the other buffer (or cannot read this one).
    const bool waiting = !current_frame_remaining_subframes_ &&
                         previous_offset == data.input_buffer_read_offset &&
                         previous_buffer == data.current_buffer;
    wrote_any |= (Consume(&output_rb, &data) > 0);

    if ((!data.IsAnyInputBufferValid() && current_frame_remaining_subframes_ == 0 &&
         !(end_of_input_pending_ && carry_valid_)) ||
        (decode_ran && data.error_status == 4) || waiting) {
      break;
    }
  }

  data.output_buffer_write_offset = output_rb.GetWriteOffset() / kOutputBytesPerBlock;

  if (wrote_any && output_rb.IsEmpty()) {
    data.output_buffer_valid = 0;
  }

  StoreContextMerged(data, initial_data, context_ptr);
  return true;
}

void XMAContext::Enable() {
  // No lock: a kick must not wait out a decode pass already in flight on this context.
  SetEnabled(true);
}

bool XMAContext::WaitIdle(bool poll) {
  if (poll) {
    return std::unique_lock(lock_, std::try_to_lock).owns_lock();
  }
  std::scoped_lock lock(lock_);
  return true;
}

void XMAContext::Clear() {
  std::lock_guard<std::mutex> lock(lock_);
  REXAPU_DEV("XMAContext: reset context {}", GetID());

  u8* context_ptr = context_host_ptr_ ? context_host_ptr_
                                      : GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  XMA_CONTEXT_DATA data(context_ptr);
  ClearLocked(&data);
  data.Store(context_ptr);
}

void XMAContext::CaptureSavepoint(SavepointState& state) {
  std::lock_guard<std::mutex> lock(lock_);
  state.input_buffer = input_buffer_;
  state.xma_frame = xma_frame_;
  std::memcpy(state.raw_frame.data(), raw_frame_ptr_, state.raw_frame.size());
  state.decoded_frame.fill(0);
  std::memcpy(state.carry_frame.data(), carry_frame_ptr_, state.carry_frame.size());
  state.remaining_subframe_blocks_in_output_buffer = remaining_subframe_blocks_in_output_buffer_;
  state.current_frame_remaining_subframes = current_frame_remaining_subframes_;
  state.loop_frame_output_limit = loop_frame_output_limit_;
  state.loop_start_skip_pending = loop_start_skip_pending_;
  state.last_stored_read_offset = last_stored_read_offset_;
  state.carry_valid = carry_valid_;
  state.double_buffered = double_buffered_;
  state.pending_output_limit = pending_output_limit_;
  state.pending_start_skip = pending_start_skip_;
  state.allocated = IsAllocated();
  state.enabled = IsEnabled();
  state.end_of_input_pending = end_of_input_pending_;
}

void XMAContext::RestoreSavepoint(const SavepointState& state) {
  std::lock_guard<std::mutex> lock(lock_);
  // The codec's transient packet state is not portable. The next decode reconstructs it from
  // the captured XMA frame and carry buffers.
  ResetDecoderState();
  input_buffer_ = state.input_buffer;
  xma_frame_ = state.xma_frame;
  raw_frame_ = state.raw_frame;
  carry_frame_ = state.carry_frame;
  raw_frame_ptr_ = raw_frame_.data();
  carry_frame_ptr_ = carry_frame_.data();
  remaining_subframe_blocks_in_output_buffer_ = state.remaining_subframe_blocks_in_output_buffer;
  current_frame_remaining_subframes_ = state.current_frame_remaining_subframes;
  loop_frame_output_limit_ = state.loop_frame_output_limit;
  loop_start_skip_pending_ = state.loop_start_skip_pending;
  last_stored_read_offset_ = state.last_stored_read_offset;
  carry_valid_ = state.carry_valid;
  double_buffered_ = state.double_buffered;
  pending_output_limit_ = state.pending_output_limit;
  pending_start_skip_ = state.pending_start_skip;
  is_allocated_.store(state.allocated, std::memory_order_release);
  is_enabled_.store(state.enabled, std::memory_order_release);
  end_of_input_pending_ = state.end_of_input_pending;
}

void XMAContext::ClearLocked(XMA_CONTEXT_DATA* data) {
  data->input_buffer_0_valid = 0;
  data->input_buffer_1_valid = 0;
  data->output_buffer_valid = 0;

  data->input_buffer_read_offset = kBitsPerPacketHeader;
  data->output_buffer_read_offset = 0;
  data->output_buffer_write_offset = 0;

  ResetDecoderState();
}

void XMAContext::ResetDecoderState() {
  if (av_context_) {
    av_context_->sample_rate = 0;
    av_context_->channels = 0;
  }
  raw_frame_.fill(0);
  carry_frame_.fill(0);
  raw_frame_ptr_ = raw_frame_.data();
  carry_frame_ptr_ = carry_frame_.data();
  carry_valid_ = false;
  end_of_input_pending_ = false;
  pending_output_limit_ = 0;
  pending_start_skip_ = 0;
  current_frame_remaining_subframes_ = 0;
  double_buffered_ = false;
  loop_frame_output_limit_ = 0;
  loop_start_skip_pending_ = false;
  last_stored_read_offset_ = UINT32_MAX;
}

void XMAContext::Disable() {
  std::lock_guard<std::mutex> lock(lock_);
  SetEnabled(false);
}

void XMAContext::Release() {
  std::lock_guard<std::mutex> lock(lock_);
  REX_ASSERT(IsAllocated());

  SetAllocated(false);
  SetEnabled(false);
  ResetDecoderState();
  auto context_ptr = GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  std::memset(context_ptr, 0, sizeof(XMA_CONTEXT_DATA));
}

void XMAContext::SwapInputBuffer(XMA_CONTEXT_DATA* data) {
  if (data->current_buffer == 0) {
    data->input_buffer_0_valid = 0;
  } else {
    data->input_buffer_1_valid = 0;
  }
  data->current_buffer ^= 1;
  data->input_buffer_read_offset = kBitsPerPacketHeader;
}

void XMAContext::UpdateLoopStatus(XMA_CONTEXT_DATA* data) {
  // A loop end inside the packet header (an unset 0 included) is no loop end: clamping it to the header
  // looped on frame 0 forever (upstream rexglue PR 638).
  if (data->loop_count == 0 || data->loop_end < kBitsPerPacketHeader) {
    return;
  }

  const u32 loop_start = std::max(kBitsPerPacketHeader, data->loop_start);

  if (data->input_buffer_read_offset != data->loop_end) {
    return;
  }

  data->input_buffer_read_offset = loop_start;
  loop_start_skip_pending_ = true;

  if (data->loop_count < 255) {
    data->loop_count--;
  }
}

int XMAContext::GetSampleRate(int id) {
  return kIdToSampleRate[std::min(id, 3)];
}

i16 XMAContext::GetPacketNumber(size_t size, size_t bit_offset) {
  if (bit_offset < kBitsPerPacketHeader) {
    REX_ASSERT_ALWAYS();
    return -1;
  }
  if (bit_offset >= (size << 3)) {
    REX_ASSERT_ALWAYS();
    return -1;
  }
  size_t byte_offset = bit_offset >> 3;
  size_t packet_number = byte_offset / kBytesPerPacket;
  return static_cast<i16>(packet_number);
}

u32 XMAContext::GetCurrentInputBufferSize(XMA_CONTEXT_DATA* data) {
  return data->GetCurrentInputBufferPacketCount() * kBytesPerPacket;
}

u8* XMAContext::GetCurrentInputBuffer(XMA_CONTEXT_DATA* data) const {
  return GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress());
}

const u8* XMAContext::GetNextPacket(XMA_CONTEXT_DATA* data, u32 next_packet_index,
                                    u32 current_input_packet_count) const {
  if (next_packet_index < current_input_packet_count) {
    return GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress()) +
           size_t{next_packet_index} * kBytesPerPacket;
  }

  const u8 next_buffer_index = data->current_buffer ^ 1;
  if (!data->IsInputBufferValid(next_buffer_index)) {
    return nullptr;
  }

  const u32 next_buffer_address = data->GetInputBufferAddress(next_buffer_index);
  if (!next_buffer_address) {
    REXAPU_FAIL(nullptr, "XMAContext {}: Buffer marked valid but has null pointer!", GetID());
  }

  return GetAddressSpace()->TranslatePhysical(next_buffer_address);
}

u32 XMAContext::GetNextPacketReadOffset(u8* buffer, u32 next_packet_index,
                                        u32 current_input_packet_count) {
  while (next_packet_index < current_input_packet_count) {
    u8* next_packet = buffer + size_t{next_packet_index} * kBytesPerPacket;
    const u32 packet_frame_offset = xma::GetPacketFrameOffset(next_packet);

    if (packet_frame_offset <= kMaxFrameSizeInBits) {
      return (next_packet_index * kBitsPerPacket) + packet_frame_offset;
    }
    next_packet_index =
        xma::NextStreamPacket(next_packet, next_packet_index, current_input_packet_count);
  }

  return kBitsPerPacketHeader;
}

memory::RingBuffer XMAContext::PrepareOutputRingBuffer(XMA_CONTEXT_DATA* data) {
  const u32 output_capacity = data->output_buffer_block_count * kOutputBytesPerBlock;
  const u32 output_read_offset = data->output_buffer_read_offset * kOutputBytesPerBlock;
  const u32 output_write_offset = data->output_buffer_write_offset * kOutputBytesPerBlock;

  if (output_capacity > kOutputMaxSizeBytes) {
    REXAPU_WARN(
        "XMAContext {}: Output buffer exceeds expected size! "
        "(size {}, max {})",
        GetID(), output_capacity, kOutputMaxSizeBytes);
  }

  u8* output_buffer = GetAddressSpace()->TranslatePhysical(data->output_buffer_ptr);

  memory::RingBuffer output_rb(output_buffer, output_capacity);
  output_rb.SetReadOffset(output_read_offset);
  output_rb.SetWriteOffset(output_write_offset);
  remaining_subframe_blocks_in_output_buffer_ =
      static_cast<i32>(output_rb.GetWriteCount() / kOutputBytesPerBlock);

  return output_rb;
}

PacketFrame XMAContext::GetPacketInfo(const u8* packet, u32 frame_offset) {
  PacketFrame packet_info = {};

  const u32 first_frame_offset = xma::GetPacketFrameOffset(packet);
  u32 offset = std::min(first_frame_offset, kBitsPerPacket);

  if (frame_offset < first_frame_offset) {
    packet_info.current_frame = 0;
    packet_info.current_frame_size = first_frame_offset - frame_offset;
  }

  const bool is_xma2 = xma::IsPacketXMA2Type(packet);
  while (true) {
    const u32 remaining = kBitsPerPacket - offset;
    if (remaining < kBitsPerFrameHeader) {
      // A frame header that starts here continues in the next packet. Count the frame, or the one
      // before it reads as the packet's last and this one is skipped; Decode joins both fragments.
      // XMA2 headers count the frames that begin here themselves (below), so trust them there.
      if (remaining && !is_xma2) {
        if (offset == frame_offset) {
          packet_info.current_frame = packet_info.frame_count;
        }
        packet_info.frame_count++;
      }
      break;
    }

    const u32 frame_size = PeekBits15(packet, offset);
    if (frame_size == 0 || frame_size == xma::kMaxFrameLength) {
      break;
    }

    if (offset == frame_offset) {
      packet_info.current_frame = packet_info.frame_count;
      packet_info.current_frame_size = frame_size;
    }

    packet_info.frame_count++;

    if (frame_size > remaining) {
      break;
    }

    offset += frame_size;
    if (PeekBit1(packet, offset - 1) == 0) {
      break;
    }
  }

  if (is_xma2) {
    const u8 xma2_frame_count = xma::GetPacketFrameCount(packet);
    if (xma2_frame_count > packet_info.frame_count) {
      if (packet_info.current_frame_size == 0) {
        packet_info.current_frame = packet_info.frame_count;
      }
      packet_info.frame_count = xma2_frame_count;
    }
  }
  return packet_info;
}

void XMAContext::StoreContextMerged(const XMA_CONTEXT_DATA& data,
                                    const XMA_CONTEXT_DATA& initial_data, u8* context_ptr) {
  XMA_CONTEXT_DATA fresh(context_ptr);

  fresh.loop_count = data.loop_count;
  fresh.output_buffer_write_offset = data.output_buffer_write_offset;
  if (initial_data.input_buffer_0_valid && !data.input_buffer_0_valid) {
    fresh.input_buffer_0_valid = 0;
  }
  if (initial_data.input_buffer_1_valid && !data.input_buffer_1_valid) {
    fresh.input_buffer_1_valid = 0;
  }

  if (initial_data.output_buffer_valid && !data.output_buffer_valid) {
    fresh.output_buffer_valid = 0;
  }
  // The decoder clears the decode position's start subframe once it has skipped them.
  if (initial_data.output_buffer_padding && !data.output_buffer_padding) {
    fresh.output_buffer_padding = 0;
  }

  fresh.input_buffer_read_offset = data.input_buffer_read_offset;
  fresh.error_status = data.error_status;
  fresh.current_buffer = data.current_buffer;

  fresh.Store(context_ptr);
  last_stored_read_offset_ = fresh.input_buffer_read_offset;
}

u8 XMAContext::Consume(memory::RingBuffer* output_rb, const XMA_CONTEXT_DATA* data) {
  if (!current_frame_remaining_subframes_) {
    return 0;
  }

  const u8 total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock) << data->is_stereo;
  REX_ASSERT(current_frame_remaining_subframes_ <= total_subframes);
  const u8 consumed = total_subframes - current_frame_remaining_subframes_;
  if (loop_frame_output_limit_ > 0) {
    if (consumed >= loop_frame_output_limit_) {
      remaining_subframe_blocks_in_output_buffer_ -= data->output_buffer_padding;
      current_frame_remaining_subframes_ = 0;
      loop_frame_output_limit_ = 0;
      return 0;
    }
  }

  const u8 subframe_decode_count_min = std::max(static_cast<u32>(1), data->subframe_decode_count);
  i8 subframes_to_write = std::min(static_cast<i8>(current_frame_remaining_subframes_),
                                   static_cast<i8>(subframe_decode_count_min));

  if (loop_frame_output_limit_ > 0) {
    const i8 remaining_until_limit = static_cast<i8>(loop_frame_output_limit_ - consumed);
    if (subframes_to_write > remaining_until_limit) {
      subframes_to_write = remaining_until_limit;
    }
  }

  const i8 raw_frame_read_offset = static_cast<i8>(consumed);

  output_rb->Write(
      raw_frame_ptr_ + static_cast<i64>(kOutputBytesPerBlock) * raw_frame_read_offset,
      static_cast<size_t>(subframes_to_write) * kOutputBytesPerBlock);

  const i8 headroom = (current_frame_remaining_subframes_ - subframes_to_write == 0)
                          ? static_cast<i8>(data->output_buffer_padding)
                          : i8{0};

  remaining_subframe_blocks_in_output_buffer_ -= subframes_to_write + headroom;
  current_frame_remaining_subframes_ -= subframes_to_write;
  return static_cast<u8>(subframes_to_write);
}

int XMAContext::PrepareDecoder(int sample_rate, bool is_two_channel) {
  sample_rate = GetSampleRate(sample_rate);

  u32 channels = is_two_channel ? 2 : 1;
  if (av_context_->sample_rate != sample_rate ||
      av_context_->channels != static_cast<int>(channels)) {
    REXAPU_DEV("XMAContext {}: Codec reinit, rate {} to {}, channels {} to {}", GetID(),
               av_context_->sample_rate, sample_rate, av_context_->channels, channels);
    std::lock_guard<std::mutex> init_lock(g_xma_codec_init_mutex);
    avcodec_free_context(&av_context_);
    av_context_ = avcodec_alloc_context3(av_codec_);

    av_context_->sample_rate = sample_rate;
    av_context_->channels = static_cast<int>(channels);
    av_context_->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;

    if (avcodec_open2(av_context_, av_codec_, nullptr) < 0) {
      REXAPU_FAIL(-1, "XMAContext: Failed to reopen FFmpeg context");
    }
    return 1;
  }
  return 0;
}

void XMAContext::PreparePacket(u32 frame_size, u32 frame_padding) {
  av_packet_->data = xma_frame_.data();
  av_packet_->size = static_cast<int>(1 + ((frame_padding + frame_size) / 8) +
                                      (((frame_padding + frame_size) % 8) ? 1 : 0));

  auto padding_end = av_packet_->size * 8 - (8 + frame_padding + frame_size);
  REX_ASSERT(padding_end < 8);
  xma_frame_[0] = ((frame_padding & 7) << 5) | ((padding_end & 7) << 2);
}

bool XMAContext::DecodePacket(AVCodecContext* av_context, const AVPacket* av_packet,
                              AVFrame* av_frame) const {
  auto ret = avcodec_send_packet(av_context, av_packet);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_FAIL(false, "XMAContext {}: Error sending packet for decoding, {} ({})", GetID(), errbuf,
                ret);
  }
  ret = avcodec_receive_frame(av_context, av_frame);

  if (ret == AVERROR(EAGAIN)) {
    return false;
  }
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_FAIL(false, "XMAContext {}: Error during decoding, {} ({})", GetID(), errbuf, ret);
  }
  return true;
}

void XMAContext::Decode(XMA_CONTEXT_DATA* data) {
  REX_PROFILE_SCOPE("apu");

  if (!data->IsAnyInputBufferValid()) {
    return;
  }

  if (current_frame_remaining_subframes_ > 0) {
    return;
  }

  // Re-evaluate error_status on this decode attempt so recovering after a missing refill does not
  // leave Work() breaking after one iteration per kick; active errors below set it again.
  data->error_status = 0;

  if (!data->IsCurrentInputBufferValid()) {
    SwapInputBuffer(data);
    if (!data->IsCurrentInputBufferValid()) {
      return;
    }
  }

  u8* current_input_buffer = GetCurrentInputBuffer(data);

  bool is_loop_end_frame = false;
  if (data->loop_count > 0 && data->loop_end >= kBitsPerPacketHeader) {
    is_loop_end_frame = (data->input_buffer_read_offset == data->loop_end);
  }

  if (!data->output_buffer_block_count) {
    REXAPU_ERROR("XMAContext {}: Received 0 for output_buffer_block_count!", GetID());
    return;
  }

  if (data->input_buffer_read_offset < kBitsPerPacketHeader) {
    data->input_buffer_read_offset = kBitsPerPacketHeader;
  }

  const u32 current_input_size = GetCurrentInputBufferSize(data);
  const u32 current_input_packet_count = current_input_size / kBytesPerPacket;

  if (data->input_buffer_read_offset >= size_t{current_input_size} * 8) {
    REXAPU_ERROR("XMAContext {}: Input read offset {} is at or past the end of the input buffer",
                 GetID(), static_cast<u32>(data->input_buffer_read_offset));
    SwapInputBuffer(data);
    return;
  }

  const i16 packet_index = GetPacketNumber(current_input_size, data->input_buffer_read_offset);

  if (packet_index == -1) {
    REXAPU_ERROR("XMAContext {}: Invalid packet index, input read offset {}", GetID(),
                 static_cast<u32>(data->input_buffer_read_offset));
    return;
  }

  u8* packet = current_input_buffer + static_cast<size_t>(packet_index) * kBytesPerPacket;
  const u32 packet_first_frame_offset = xma::GetPacketFrameOffset(packet);
  if (packet_first_frame_offset > kMaxFrameSizeInBits) {
    // Continuation-only packet with no frame starting inside it: advance to the next stream packet.
    const u32 next_packet_index =
        xma::NextStreamPacket(packet, packet_index, current_input_packet_count);
    const u32 next_input_offset = GetNextPacketReadOffset(current_input_buffer, next_packet_index,
                                                          current_input_packet_count);
    if (next_input_offset == kBitsPerPacketHeader) {
      SwapInputBuffer(data);
    }
    data->input_buffer_read_offset = next_input_offset;
    return;
  }
  u32 relative_offset = data->input_buffer_read_offset % kBitsPerPacket;

  if (relative_offset < packet_first_frame_offset) {
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + packet_first_frame_offset;
    relative_offset = packet_first_frame_offset;
  }

  const u8 skip_count = xma::GetPacketSkipCount(packet);

  if (skip_count == 0xFF) {
    u32 next_input_offset =
        GetNextPacketReadOffset(current_input_buffer, packet_index + 1, current_input_packet_count);
    if (next_input_offset == kBitsPerPacketHeader) {
      SwapInputBuffer(data);
    }
    data->input_buffer_read_offset = next_input_offset;
    return;
  }

  PacketFrame packet_info = GetPacketInfo(packet, relative_offset);
  const u32 packet_to_skip = skip_count + 1;
  const u32 next_packet_index = packet_index + packet_to_skip;
  // A frame running past this buffer continues in the other one, which the game may not have
  // refilled yet. Only a game that has had both buffers queued at once will refill it while this
  // one is held; a one-buffer-at-a-time game waits for this one to be released instead.
  const bool rest_not_refilled = double_buffered_ &&
                                 current_input_packet_count <= next_packet_index &&
                                 !data->IsInputBufferValid(1 - data->current_buffer);

  if (packet_info.current_frame_size == 0) {
    const u8* next_packet = GetNextPacket(data, next_packet_index, current_input_packet_count);
    if (!next_packet) {
      // Only the header's start is here: keep this buffer until the game refills the other one.
      if (relative_offset < kBitsPerPacket &&
          relative_offset + kBitsPerFrameHeader > kBitsPerPacket && rest_not_refilled) {
        return;
      }
      SwapInputBuffer(data);
      return;
    }
    const size_t hdr_byte_off = relative_offset >> 3;
    const size_t hdr_bit_in_byte = relative_offset & 7u;
    const size_t avail_from_cur = std::min<size_t>(4, kBytesPerPacket - hdr_byte_off);
    u8 hdr[8]{};
    std::memcpy(hdr, packet + hdr_byte_off, avail_from_cur);
    if (avail_from_cur < 4) {
      std::memcpy(hdr + avail_from_cur, next_packet + kBytesPerPacketHeader, 4 - avail_from_cur);
    }
    const u32 frame_size = PeekBits15(hdr, hdr_bit_in_byte);
    if (frame_size == xma::kMaxFrameLength) {
      data->error_status = 4;
      return;
    }
    if (frame_size == 0) {  // padding, no frame: go on at the next packet's first frame
      const u32 next_input_offset = GetNextPacketReadOffset(current_input_buffer, next_packet_index,
                                                            current_input_packet_count);
      if (next_input_offset == kBitsPerPacketHeader) {
        SwapInputBuffer(data);
      }
      data->input_buffer_read_offset = next_input_offset;
      return;
    }
    packet_info.current_frame_size = frame_size;
  }

  const u32 bits_remaining_in_packet = kBitsPerPacket - relative_offset;
  const u32 bits_to_copy = std::min(bits_remaining_in_packet, packet_info.current_frame_size);

  if (bits_to_copy == 0) {
    REXAPU_ERROR("XMAContext {}: There are no bits to copy!", GetID());
    SwapInputBuffer(data);
    return;
  }

  const u32 max_copy_bits =
      std::min<u32>(packet_info.current_frame_size,
                    kBytesPerPacketData * 2 * 8 - (relative_offset - kBitsPerPacketHeader));
  u32 padding_start = 0;
  if (bits_remaining_in_packet >= packet_info.current_frame_size) {
    // Common case (~90%): frame fits entirely inside the current packet — copy directly.
    padding_start = CopyBitsToXmaFrame(xma_frame_.data() + 1, xma_frame_.size() - 1, packet,
                                       relative_offset, max_copy_bits);
  } else {
    // Frame crosses into the next packet: stitch only the needed byte span in input_buffer_.
    const size_t start_byte = (relative_offset - kBitsPerPacketHeader) >> 3;
    const size_t bit_in_byte = (relative_offset - kBitsPerPacketHeader) & 7u;
    const size_t first_bytes = kBytesPerPacketData - start_byte;
    const size_t total_bytes = (bit_in_byte + max_copy_bits + 7u) >> 3;
    const size_t second_bytes = total_bytes > first_bytes ? total_bytes - first_bytes : 0;

    if (packet_info.IsLastFrameInPacket()) {
      const u8* next_packet = GetNextPacket(data, next_packet_index, current_input_packet_count);
      if (!next_packet) {
        if (rest_not_refilled) {
          return;  // wait for the refill instead of failing the context
        }
        data->error_status = 4;
        return;
      }
      std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader + start_byte, first_bytes);
      const size_t copy_second = std::min(second_bytes, size_t{kBytesPerPacketData});
      std::memcpy(input_buffer_.data() + first_bytes, next_packet + kBytesPerPacketHeader,
                  copy_second);
      if (second_bytes > copy_second) {
        std::memset(input_buffer_.data() + first_bytes + copy_second, 0,
                    second_bytes - copy_second);
      }
    } else {
      std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader + start_byte, first_bytes);
      if (second_bytes) {
        std::memset(input_buffer_.data() + first_bytes, 0, second_bytes);
      }
    }
    padding_start = CopyBitsToXmaFrame(xma_frame_.data() + 1, xma_frame_.size() - 1,
                                       input_buffer_.data(), bit_in_byte, max_copy_bits);
  }

  if (PrepareDecoder(data->sample_rate, static_cast<bool>(data->is_stereo)) == 1) {
    // A reopened codec restarts its output, so the carried tail is stale.
    carry_valid_ = false;
  }
  PreparePacket(packet_info.current_frame_size, padding_start);
  const bool decoded = DecodePacket(av_context_, av_packet_, av_frame_);
  if (decoded) {
    const bool is_two_channel = static_cast<bool>(data->is_stereo);
    const auto** frame_samples = reinterpret_cast<const u8**>(&av_frame_->data);
    const size_t pad_bytes = kDecoderStartPadding * kBytesPerSample << data->is_stereo;
    const size_t carry_bytes = (kBytesPerFrameChannel << data->is_stereo) - pad_bytes;

    const u8 decoded_output_limit =
        is_loop_end_frame ? static_cast<u8>((data->loop_subframe_end + 1) << data->is_stereo) : 0;
    const u8 decoded_start_skip =
        loop_start_skip_pending_ ? static_cast<u8>(data->loop_subframe_skip << data->is_stereo) : 0;
    loop_start_skip_pending_ = false;

    if (carry_valid_) {
      // Write leading padding directly after the carried tail to finish the previous frame,
      // and write the new carry tail directly into the other ping-pong buffer (zero memcpy).
      ConvertFrameRange(frame_samples, is_two_channel, 0, kDecoderStartPadding,
                        carry_frame_ptr_ + carry_bytes);
      ConvertFrameRange(frame_samples, is_two_channel, kDecoderStartPadding,
                        kSamplesPerFrame - kDecoderStartPadding, raw_frame_ptr_);
      std::swap(raw_frame_ptr_, carry_frame_ptr_);
      FinalizeEmittedFrame(data);
    } else {
      // First frame after reset: leading start padding is discarded, convert only the carry tail.
      ConvertFrameRange(frame_samples, is_two_channel, kDecoderStartPadding,
                        kSamplesPerFrame - kDecoderStartPadding, carry_frame_ptr_);
      carry_valid_ = true;
    }

    pending_output_limit_ = decoded_output_limit;
    pending_start_skip_ = decoded_start_skip;
  } else {
    // A skipped frame breaks adjacency, so the carry is discarded.
    carry_valid_ = false;
  }

  if (is_loop_end_frame) {
    UpdateLoopStatus(data);
    return;
  }

  if (!packet_info.IsLastFrameInPacket()) {
    const u32 next_frame_offset = (data->input_buffer_read_offset + bits_to_copy) % kBitsPerPacket;
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + next_frame_offset;
    return;
  }

  u32 next_input_offset =
      GetNextPacketReadOffset(current_input_buffer, next_packet_index, current_input_packet_count);

  if (next_input_offset == kBitsPerPacketHeader) {
    SwapInputBuffer(data);
    if (data->IsAnyInputBufferValid()) {
      next_input_offset = xma::GetPacketFrameOffset(
          GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress()));

      if (next_input_offset > kMaxFrameSizeInBits) {
        SwapInputBuffer(data);
        return;
      }
    }
  }
  data->input_buffer_read_offset = next_input_offset;
}

void XMAContext::FinalizeEmittedFrame(XMA_CONTEXT_DATA* data) {
  current_frame_remaining_subframes_ = 4 << data->is_stereo;
  loop_frame_output_limit_ = pending_output_limit_;
  current_frame_remaining_subframes_ -=
      std::min(pending_start_skip_, current_frame_remaining_subframes_);

  // Decode position start: skip the leading subframes the game asked for, then clear the count.
  if (data->output_buffer_padding) {
    const u8 skip = static_cast<u8>(data->output_buffer_padding << data->is_stereo);
    if (skip < current_frame_remaining_subframes_) {
      REXAPU_INFO("XMA: decode position, skipping {} leading subframes", skip);
      current_frame_remaining_subframes_ -= skip;
    }
    data->output_buffer_padding = 0;
  }
}

void XMAContext::FlushCarryFrame(XMA_CONTEXT_DATA* data) {
  const size_t pad_bytes = kDecoderStartPadding * kBytesPerSample << data->is_stereo;
  const size_t carry_bytes = (kBytesPerFrameChannel << data->is_stereo) - pad_bytes;
  std::memset(carry_frame_ptr_ + carry_bytes, 0, pad_bytes);
  std::swap(raw_frame_ptr_, carry_frame_ptr_);
  FinalizeEmittedFrame(data);
  carry_valid_ = false;
  end_of_input_pending_ = false;
  pending_output_limit_ = 0;
  pending_start_skip_ = 0;
}

void XMAContext::ConvertFrameRange(const u8** samples, bool is_two_channel, u32 start_sample,
                                   u32 sample_count, u8* output_buffer) {
  constexpr f32 kScale = (1 << 15) - 1;
  auto* out = reinterpret_cast<i16*>(output_buffer);
  const auto* in_channel_0 = reinterpret_cast<const f32*>(samples[0]) + start_sample;
  REX_ASSERT((sample_count % 8) == 0);

#if defined(__aarch64__) || defined(_M_ARM64)
  const float32x4_t scale_v = vdupq_n_f32(kScale);
  if (is_two_channel) {
    const auto* in_channel_1 = reinterpret_cast<const f32*>(samples[1]) + start_sample;
    for (u32 i = 0; i < sample_count; i += 8) {
      const float32x4_t l0 = vmulq_f32(vld1q_f32(in_channel_0 + i), scale_v);
      const float32x4_t l1 = vmulq_f32(vld1q_f32(in_channel_0 + i + 4), scale_v);
      const float32x4_t r0 = vmulq_f32(vld1q_f32(in_channel_1 + i), scale_v);
      const float32x4_t r1 = vmulq_f32(vld1q_f32(in_channel_1 + i + 4), scale_v);
      const int16x8_t li = vqmovn_high_s32(vqmovn_s32(vcvtnq_s32_f32(l0)), vcvtnq_s32_f32(l1));
      const int16x8_t ri = vqmovn_high_s32(vqmovn_s32(vcvtnq_s32_f32(r0)), vcvtnq_s32_f32(r1));
      int16x8x2_t interleaved;
      interleaved.val[0] = vreinterpretq_s16_u8(vrev16q_u8(vreinterpretq_u8_s16(li)));
      interleaved.val[1] = vreinterpretq_s16_u8(vrev16q_u8(vreinterpretq_u8_s16(ri)));
      vst2q_s16(out + size_t{i} * 2, interleaved);
    }
  } else {
    for (u32 i = 0; i < sample_count; i += 8) {
      const float32x4_t v0 = vmulq_f32(vld1q_f32(in_channel_0 + i), scale_v);
      const float32x4_t v1 = vmulq_f32(vld1q_f32(in_channel_0 + i + 4), scale_v);
      const int16x8_t vi = vqmovn_high_s32(vqmovn_s32(vcvtnq_s32_f32(v0)), vcvtnq_s32_f32(v1));
      vst1q_u8(reinterpret_cast<u8*>(out + i), vrev16q_u8(vreinterpretq_u8_s16(vi)));
    }
  }
#else
  const simde__m128 scale_mm = simde_mm_set1_ps(kScale);
  if (is_two_channel) {
    const auto* in_channel_1 = reinterpret_cast<const f32*>(samples[1]) + start_sample;
    const simde__m128i shufmask =
        simde_mm_set_epi8(14, 15, 6, 7, 12, 13, 4, 5, 10, 11, 2, 3, 8, 9, 0, 1);
    for (u32 i = 0; i < sample_count; i += 4) {
      simde__m128 in_mm0 = simde_mm_loadu_ps(&in_channel_0[i]);
      simde__m128 in_mm1 = simde_mm_loadu_ps(&in_channel_1[i]);
      in_mm0 = simde_mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = simde_mm_mul_ps(in_mm1, scale_mm);
      simde__m128i out_mm0 = simde_mm_cvtps_epi32(in_mm0);
      simde__m128i out_mm1 = simde_mm_cvtps_epi32(in_mm1);
      simde__m128i out_mm = simde_mm_packs_epi32(out_mm0, out_mm1);
      out_mm = simde_mm_shuffle_epi8(out_mm, shufmask);
      simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(&out[size_t{i} * 2]), out_mm);
    }
  } else {
    const simde__m128i shufmask =
        simde_mm_set_epi8(14, 15, 12, 13, 10, 11, 8, 9, 6, 7, 4, 5, 2, 3, 0, 1);
    for (u32 i = 0; i < sample_count; i += 8) {
      simde__m128 in_mm0 = simde_mm_loadu_ps(&in_channel_0[i]);
      simde__m128 in_mm1 = simde_mm_loadu_ps(&in_channel_0[i + 4]);
      in_mm0 = simde_mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = simde_mm_mul_ps(in_mm1, scale_mm);
      simde__m128i out_mm0 = simde_mm_cvtps_epi32(in_mm0);
      simde__m128i out_mm1 = simde_mm_cvtps_epi32(in_mm1);
      simde__m128i out_mm = simde_mm_packs_epi32(out_mm0, out_mm1);
      out_mm = simde_mm_shuffle_epi8(out_mm, shufmask);
      simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(&out[i]), out_mm);
    }
  }
#endif
}

void XMAContext::ConvertFrame(const u8** samples, bool is_two_channel, u8* output_buffer) {
  static_assert(kSamplesPerFrame % 8 == 0);
  static_assert(kDecoderStartPadding % 8 == 0);
  ConvertFrameRange(samples, is_two_channel, 0, kSamplesPerFrame, output_buffer);
}

}  // namespace rex::kernel
