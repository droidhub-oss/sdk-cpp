#pragma once

// Makes real H.264 without an encoder, for the encoded-video test. Every frame
// carries its own number: its Gray code, one bit per macroblock, black or
// white. A keyframe holds every macroblock; a delta frame holds only the one
// that changed since the frame before, so a viewer reads a delta frame's number
// right only when everything since the last keyframe reached it.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace h264 {

constexpr int Width = 128, Height = 64;  // 8 by 4 macroblocks
constexpr int Bits = 16;                 // numbers up to 65535

/** Writes H.264's syntax elements (ITU-T H.264, 7.2 and 9.1). */
class BitWriter {
 public:
  void bits(std::uint32_t value, int count) {
    while (count-- > 0) bit((value >> count) & 1);
  }
  /** Unsigned Exp-Golomb. */
  void ue(std::uint32_t value) {
    int length = 0;
    while ((value + 1) >> (length + 1)) ++length;
    bits(0, length);
    bits(value + 1, length + 1);
  }
  void align() {
    while (used_ != 0) bit(0);
  }
  void end() {
    bit(1);
    align();
  }
  const std::vector<std::uint8_t>& bytes() const { return bytes_; }

 private:
  void bit(std::uint32_t b) {
    if (used_ == 0) bytes_.push_back(0);
    bytes_.back() = static_cast<std::uint8_t>(bytes_.back() | (b << (7 - used_)));
    used_ = (used_ + 1) % 8;
  }
  std::vector<std::uint8_t> bytes_;
  int used_ = 0;
};

class Pattern {
 public:
  /** The access unit for `number`, one more than the last call's unless it's a keyframe. */
  std::vector<std::uint8_t> frame(std::uint32_t number, bool keyframe) {
    std::vector<std::uint8_t> out;
    const std::uint32_t gray = number ^ (number >> 1);
    BitWriter slice;
    slice.ue(0);                 // first_mb_in_slice
    slice.ue(keyframe ? 7 : 5);  // slice_type: I or P
    slice.ue(0);                 // pic_parameter_set_id
    frameNum_ = keyframe ? 0 : (frameNum_ + 1) % 256;
    slice.bits(frameNum_, 8);
    if (keyframe) {
      slice.ue(idrId_ ^= 1);  // two keyframes in a row have different ids
      slice.bits(0, 2);       // no_output_of_prior_pics_flag, long_term_reference_flag
    } else {
      slice.bits(0, 3);  // no override of the reference count, list or marking
    }
    slice.ue(0);  // slice_qp_delta
    slice.ue(1);  // disable_deblocking_filter_idc
    if (keyframe) {
      parameterSets(out);
      for (int mb = 0; mb < Macroblocks; ++mb) {
        slice.ue(25);  // I_PCM
        pcm(slice, lit(gray, mb));
      }
    } else {
      const std::uint32_t changed = gray ^ ((number - 1) ^ ((number - 1) >> 1));
      int mb = 0;
      while (!((changed >> mb) & 1)) ++mb;
      slice.ue(static_cast<std::uint32_t>(mb));  // mb_skip_run
      slice.ue(30);                              // I_PCM in a P slice
      pcm(slice, lit(gray, mb));
      slice.ue(static_cast<std::uint32_t>(Macroblocks - mb - 1));
    }
    slice.end();
    nal(out, keyframe ? 0x65 : 0x41, slice.bytes());
    return out;
  }

  /** The number a decoded picture shows. `luma` is its Y plane, Width bytes a row. */
  static std::uint32_t read(const std::uint8_t* luma) {
    std::uint32_t gray = 0;
    for (int mb = 0; mb < Bits; ++mb) {
      const int x = (mb % MbWide) * 16 + 8, y = (mb / MbWide) * 16 + 8;
      if (luma[y * Width + x] > 128) gray |= 1u << mb;
    }
    std::uint32_t number = 0;
    for (; gray; gray >>= 1) number ^= gray;
    return number;
  }

 private:
  static constexpr int MbWide = Width / 16, Macroblocks = MbWide * (Height / 16);

  static bool lit(std::uint32_t gray, int mb) { return mb < Bits && ((gray >> mb) & 1); }

  static void pcm(BitWriter& w, bool on) {
    w.align();
    for (int i = 0; i < 256; ++i) w.bits(on ? 235 : 16, 8);
    for (int i = 0; i < 128; ++i) w.bits(128, 8);
  }

  static void parameterSets(std::vector<std::uint8_t>& out) {
    BitWriter sps;
    sps.bits(66, 8);    // profile_idc: Baseline...
    sps.bits(0xe0, 8);  // ...constrained
    sps.bits(31, 8);    // level 3.1
    sps.ue(0);          // seq_parameter_set_id
    sps.ue(4);          // frame_num is 8 bits
    sps.ue(2);          // pic_order_cnt_type: shown in the order they're decoded
    sps.ue(1);          // max_num_ref_frames
    sps.bits(0, 1);     // gaps_in_frame_num_value_allowed_flag
    sps.ue(MbWide - 1);
    sps.ue(Height / 16 - 1);
    sps.bits(3, 2);  // frame_mbs_only_flag, direct_8x8_inference_flag
    sps.bits(0, 2);  // no cropping, no VUI
    sps.end();
    nal(out, 0x67, sps.bytes());

    BitWriter pps;
    pps.ue(0);       // pic_parameter_set_id
    pps.ue(0);       // seq_parameter_set_id
    pps.bits(0, 2);  // CAVLC, no bottom_field_pic_order
    pps.ue(0);       // one slice group
    pps.ue(0);       // one reference, list 0
    pps.ue(0);       // and list 1
    pps.bits(0, 3);  // no weighted prediction
    pps.ue(0);       // pic_init_qp_minus26
    pps.ue(0);       // pic_init_qs_minus26
    pps.ue(0);       // chroma_qp_index_offset
    pps.bits(4, 3);  // deblocking_filter_control_present_flag only
    pps.end();
    nal(out, 0x68, pps.bytes());
  }

  /** One NAL unit in Annex B, with emulation prevention. */
  static void nal(std::vector<std::uint8_t>& out, std::uint8_t header, const std::vector<std::uint8_t>& payload) {
    out.insert(out.end(), {0, 0, 0, 1, header});
    int zeros = 0;
    for (std::uint8_t byte : payload) {
      if (zeros == 2 && byte <= 3) {
        out.push_back(3);
        zeros = 0;
      }
      out.push_back(byte);
      zeros = byte == 0 ? zeros + 1 : 0;
    }
  }

  std::uint32_t frameNum_ = 0;
  std::uint32_t idrId_ = 0;
};

}  // namespace h264
