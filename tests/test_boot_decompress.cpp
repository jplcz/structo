// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>

#include "test_global.hpp"
#include <reloco/lifetime.hpp>
#include <structo/boot/decompress.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace boot = structo::boot;
using reloco::error;

namespace {

using bytes = std::vector<std::uint8_t>;

reloco::span<const std::byte> view(const bytes &b) {
  const reloco::span<const std::uint8_t> s(b.data(), b.size());
  return s.as_bytes();
}

std::string text(const std::vector<std::byte> &out, std::size_t n) {
  RELOCO_UNSAFE("only this thread uses the static workspace") {
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) {
      s.at(i) = static_cast<char>(out[i]);
    }
    return s;
  }
}

bytes cat(std::initializer_list<bytes> parts) {
  RELOCO_UNSAFE("only this thread uses the static workspace") {
    bytes out;
    for (const bytes &p : parts) {
      out.insert(out.end(), p.begin(), p.end());
    }
    return out;
  }
}

// "Hello, hello, hello, hello! deflate deflate deflate deflate." compressed by Python's zlib/gzip.
const std::string deflate_text = "Hello, hello, hello, hello! deflate deflate deflate deflate.";
const bytes gzip_member = {0x1F, 0x8B, 0x08, 0x08, 0x00, 0x00, 0x00, 0x00, 0x02, 0xFF, 0x61, 0x2E,
                           0x74, 0x78, 0x74, 0x00, 0xF3, 0x48, 0xCD, 0xC9, 0xC9, 0xD7, 0x51, 0xC8,
                           0xC0, 0xA4, 0x14, 0x15, 0x52, 0x52, 0xD3, 0x72, 0x12, 0x4B, 0x52, 0x71,
                           0xD1, 0x7A, 0x00, 0x98, 0xFF, 0xB4, 0xD5, 0x3C, 0x00, 0x00, 0x00};
const bytes zlib_stream = {0x78, 0xDA, 0xF3, 0x48, 0xCD, 0xC9, 0xC9, 0xD7, 0x51, 0xC8, 0xC0, 0xA4, 0x14, 0x15, 0x52,
                           0x52, 0xD3, 0x72, 0x12, 0x4B, 0x52, 0x71, 0xD1, 0x7A, 0x00, 0x7C, 0xF2, 0x15, 0x38};
// "Hello, hello, hello, hello! LZ4 LZ4 LZ4 LZ4 LZ4." as an LZ4 block (liblz4).
const std::string lz4_text = "Hello, hello, hello, hello! LZ4 LZ4 LZ4 LZ4 LZ4.";
const bytes lz4_block = {0x8E, 0x48, 0x65, 0x6C, 0x6C, 0x6F, 0x2C, 0x20, 0x68, 0x07, 0x00, 0x58, 0x21,
                         0x20, 0x4C, 0x5A, 0x34, 0x04, 0x00, 0x50, 0x20, 0x4C, 0x5A, 0x34, 0x2E};

// By the zstd tool: with the size of the content, and as it writes it when it reads from a pipe, as Linux's build does.
const std::string zstd_text = "Hello, hello, hello, hello! zstd zstd zstd zstd zstd.";
const bytes zstd_frame = {0x28, 0xB5, 0x2F, 0xFD, 0x24, 0x35, 0xBD, 0x00, 0x00, 0x78, 0x48, 0x65,
                          0x6C, 0x6C, 0x6F, 0x2C, 0x20, 0x68, 0x21, 0x20, 0x7A, 0x73, 0x74, 0x64,
                          0x2E, 0x02, 0x00, 0x28, 0x74, 0x91, 0x57, 0xB8, 0x38, 0x89, 0x83, 0xF2};
const bytes zstd_piped = {0x28, 0xB5, 0x2F, 0xFD, 0x04, 0x68, 0xBD, 0x00, 0x00, 0x78, 0x48, 0x65,
                          0x6C, 0x6C, 0x6F, 0x2C, 0x20, 0x68, 0x21, 0x20, 0x7A, 0x73, 0x74, 0x64,
                          0x2E, 0x02, 0x00, 0x28, 0x74, 0x91, 0x57, 0xB8, 0x38, 0x89, 0x83, 0xF2};

/** @brief A legacy LZ4 stream as Linux builds it: magic, one block, then the appended uncompressed size. */
bytes lz4_legacy() {
  RELOCO_UNSAFE("only this thread uses the static workspace") {
    bytes out = {0x02, 0x21, 0x4C, 0x18, static_cast<std::uint8_t>(lz4_block.size()), 0, 0, 0};
    out.insert(out.end(), lz4_block.begin(), lz4_block.end());
    out.insert(out.end(), {static_cast<std::uint8_t>(lz4_text.size()), 0, 0, 0});
    return out;
  }
}

/** @brief An LZ4 frame made by reloco's compressor, with the content size recorded. */
bytes lz4_frame(const std::string &content) {
  RELOCO_UNSAFE("only this thread uses the static workspace") {
    static const test_global<reloco::lz4_compress_state> state;
    bytes out(reloco::lz4_compress_frame_bound(content.size()));
    const reloco::span<const char> in(content.data(), content.size());
    auto n = reloco::lz4_compress_frame(
        in.as_bytes(), reloco::span<std::uint8_t>(out.data(), out.size()).as_writable_bytes(), state.get());
    EXPECT_TRUE(n);
    out.resize(n.value());
    return out;
  }
}

class RELOCO_OWNER BootDecompressTest : public ::testing::Test {
protected:
  static inline const test_global<boot::payload_workspace> work;
  static inline const test_global<reloco::inflate_workspace> small_work;
  std::vector<std::byte> out = std::vector<std::byte>(1024);
  reloco::span<std::byte> sink() RELOCO_LIFETIMEBOUND { return {out.data(), out.size()}; }
};

TEST_F(BootDecompressTest, DetectsFormatsByMagic) {
  EXPECT_EQ(boot::detect_payload_format(view(gzip_member)), boot::payload_format::gzip);
  EXPECT_EQ(boot::detect_payload_format(view(zlib_stream)), boot::payload_format::zlib);
  EXPECT_EQ(boot::detect_payload_format(view(lz4_legacy())), boot::payload_format::lz4_legacy);
  EXPECT_EQ(boot::detect_payload_format(view(lz4_frame("x"))), boot::payload_format::lz4_frame);
  EXPECT_EQ(boot::detect_payload_format(view(bytes{0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00, 0x00})),
            boot::payload_format::xz);
  EXPECT_EQ(boot::detect_payload_format(view(bytes{0x5D, 0x00, 0x00, 0x80, 0x00})), boot::payload_format::lzma);
  EXPECT_EQ(boot::detect_payload_format(view(bytes{'B', 'Z', 'h', '9', '1'})), boot::payload_format::bzip2);
  EXPECT_EQ(boot::detect_payload_format(view(bytes{'B', 'Z', 'h', 'x'})), boot::payload_format::unknown);
  EXPECT_EQ(boot::detect_payload_format(view(bytes{0x89, 0x4C, 0x5A, 0x4F, 0x00, 0x0D, 0x0A, 0x1A, 0x0A})),
            boot::payload_format::lzo);
  EXPECT_EQ(boot::detect_payload_format(view(bytes{0x28, 0xB5, 0x2F, 0xFD})), boot::payload_format::zstd);
  EXPECT_EQ(boot::detect_payload_format(view(bytes{0x7F, 'E', 'L', 'F'})), boot::payload_format::unknown);
  EXPECT_EQ(boot::detect_payload_format(view(bytes{})), boot::payload_format::unknown);
  EXPECT_EQ(boot::payload_format_name(boot::payload_format::lz4_legacy), "lz4-legacy");
  EXPECT_TRUE(boot::payload_format_supported(boot::payload_format::gzip));
  EXPECT_TRUE(boot::payload_format_supported(boot::payload_format::zstd));
  EXPECT_FALSE(boot::payload_format_supported(boot::payload_format::xz));
}

TEST_F(BootDecompressTest, DecompressesEachSupportedFormat) {
  RELOCO_UNSAFE("only this thread uses the static workspace") {
    for (const bytes &blob : {gzip_member, zlib_stream}) {
      auto r = boot::decompress_payload(view(blob), sink(), work.get());
      ASSERT_TRUE(r);
      EXPECT_EQ(r->consumed, blob.size());
      EXPECT_EQ(r->members, 1U);
      EXPECT_EQ(text(out, r->produced), deflate_text);
    }
    const bytes legacy = lz4_legacy();
    auto l = boot::decompress_payload(view(legacy), sink(), work.get());
    ASSERT_TRUE(l);
    EXPECT_EQ(text(out, l->produced), lz4_text);
    EXPECT_EQ(l->consumed, legacy.size() - 4); // Linux's appended size is not part of the stream
    const bytes frame = lz4_frame(lz4_text);
    auto f = boot::decompress_payload(view(frame), sink(), work.get());
    ASSERT_TRUE(f);
    EXPECT_EQ(text(out, f->produced), lz4_text);
  }
}

TEST_F(BootDecompressTest, Zstd) {
  RELOCO_UNSAFE("only this thread uses the static workspace") {
    // A kernel: Linux appends the size. An initramfs: several, with padding, and one with a frame that is skipped.
    const bytes kernel = cat({zstd_piped, bytes{53, 0, 0, 0}});
    auto k = boot::decompress_payload(view(kernel), sink(), work.get());
    ASSERT_TRUE(k);
    EXPECT_EQ(text(out, k->produced), zstd_text);
    EXPECT_EQ(k->consumed, zstd_piped.size());
    const bytes skipped = {0x5E, 0x2A, 0x4D, 0x18, 2, 0, 0, 0, 0xAA, 0xBB};
    const bytes many = cat({zstd_frame, bytes(4, 0), skipped, zstd_piped, bytes(3, 0)});
    auto m = boot::decompress_payload(view(many), sink(), work.get());
    ASSERT_TRUE(m);
    EXPECT_EQ(text(out, m->produced), zstd_text + zstd_text);
    EXPECT_EQ(m->consumed, many.size());

    bytes corrupt = zstd_frame;
    corrupt.back() ^= 1U;
    EXPECT_EQ(boot::decompress_payload(view(corrupt), sink(), work.get()).error(), error::bad_message);
    EXPECT_EQ(boot::decompress_payload(view(zstd_frame), sink().first(52), work.get()).error(),
              error::capacity_exceeded);
    // With the small workspace: everything but zstd.
    EXPECT_EQ(boot::decompress_payload(view(zstd_frame), sink(), small_work.get()).error(),
              error::unsupported_operation);
    auto g = boot::decompress_payload(view(gzip_member), sink(), small_work.get());
    ASSERT_TRUE(g);
    EXPECT_EQ(text(out, g->produced), deflate_text);
  }
}

TEST_F(BootDecompressTest, ConcatenatedMembersWithPaddingAsInAnInitramfs) {
  RELOCO_UNSAFE("only this thread uses the static workspace") {
    const bytes blob = cat({gzip_member, bytes(3, 0), gzip_member, bytes(5, 0)});
    auto r = boot::decompress_payload(view(blob), sink(), work.get());
    ASSERT_TRUE(r);
    EXPECT_EQ(r->members, 2U);
    EXPECT_EQ(r->consumed, blob.size()); // trailing padding consumed too
    EXPECT_EQ(text(out, r->produced), deflate_text + deflate_text);

    const bytes frames = cat({lz4_frame("abc"), bytes(4, 0), lz4_frame("def")});
    auto f = boot::decompress_payload(view(frames), sink(), work.get());
    ASSERT_TRUE(f);
    EXPECT_EQ(f->members, 2U);
    EXPECT_EQ(text(out, f->produced), "abcdef");
  }
}

TEST_F(BootDecompressTest, StopsBeforeDataOfAnotherKind) {
  RELOCO_UNSAFE("only this thread uses the static workspace") {
    const bytes blob = cat({gzip_member, bytes(2, 0), bytes{'c', 'p', 'i', 'o'}});
    auto r = boot::decompress_payload(view(blob), sink(), work.get());
    ASSERT_TRUE(r);
    EXPECT_EQ(r->members, 1U);
    EXPECT_EQ(r->consumed, gzip_member.size());
  }
}

TEST_F(BootDecompressTest, Errors) {
  RELOCO_UNSAFE("only this thread uses the static workspace") {
    bytes corrupt = gzip_member;
    corrupt.at(20) ^= 0x40U;
    EXPECT_EQ(boot::decompress_payload(view(corrupt), sink(), work.get()).error(), error::bad_message);
    // A corrupt second member is an error, not the end of the payload.
    EXPECT_EQ(boot::decompress_payload(view(cat({gzip_member, corrupt})), sink(), work.get()).error(),
              error::bad_message);
    std::vector<std::byte> small(10);
    EXPECT_EQ(
        boot::decompress_payload(view(gzip_member), reloco::span<std::byte>(small.data(), small.size()), work.get())
            .error(),
        error::capacity_exceeded);
    const bytes xz = {0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00, 0x00};
    EXPECT_EQ(boot::decompress_payload(view(xz), sink(), work.get()).error(), error::unsupported_operation);
    EXPECT_EQ(boot::decompress_payload(view(bytes{1, 2, 3}), sink(), work.get()).error(), error::bad_message);
  }
}

TEST_F(BootDecompressTest, SizeHints) {
  EXPECT_EQ(boot::uncompressed_size_hint(view(gzip_member), boot::payload_format::gzip).value(), deflate_text.size());
  EXPECT_EQ(boot::uncompressed_size_hint(view(lz4_legacy()), boot::payload_format::lz4_legacy).value(),
            lz4_text.size());
  EXPECT_EQ(boot::uncompressed_size_hint(view(lz4_frame(lz4_text)), boot::payload_format::lz4_frame).value(),
            lz4_text.size());
  EXPECT_EQ(boot::uncompressed_size_hint(view(zstd_frame), boot::payload_format::zstd).value(), zstd_text.size());
  EXPECT_FALSE(boot::uncompressed_size_hint(view(zstd_piped), boot::payload_format::zstd));
  EXPECT_FALSE(boot::uncompressed_size_hint(view(bytes{0x28, 0xB5, 0x2F, 0xFD}), boot::payload_format::zstd));
  EXPECT_FALSE(boot::uncompressed_size_hint(view(zlib_stream), boot::payload_format::zlib));
}

TEST_F(BootDecompressTest, UbootImages) {
  RELOCO_UNSAFE("only this thread uses the static workspace") {
    namespace uboot = boot::uboot;
    auto make = [](const bytes &payload, uboot::compression comp) {
      bytes image(uboot::image_header_size);
      uboot::image_header fields;
      fields.os_ = uboot::os::linux_;
      fields.type = uboot::image_type::ramdisk;
      fields.comp = comp;
      EXPECT_TRUE(uboot::try_write_header(reloco::span<std::uint8_t>(image.data(), image.size()).as_writable_bytes(),
                                          view(payload), fields));
      image.insert(image.end(), payload.begin(), payload.end());
      return image;
    };
    const bytes gz_image = make(gzip_member, uboot::compression::gzip);
    auto img = uboot::try_parse_image(view(gz_image));
    ASSERT_TRUE(img);
    auto r = uboot::decompress_image(*img, sink(), work.get());
    ASSERT_TRUE(r);
    EXPECT_EQ(text(out, r->produced), deflate_text);

    const bytes lz_image = make(lz4_frame(lz4_text), uboot::compression::lz4);
    auto lz = uboot::try_parse_image(view(lz_image));
    ASSERT_TRUE(lz);
    auto lr = uboot::decompress_image(*lz, sink(), work.get());
    ASSERT_TRUE(lr);
    EXPECT_EQ(text(out, lr->produced), lz4_text);

    const bytes zs_image = make(zstd_frame, uboot::compression::zstd);
    auto zs = uboot::try_parse_image(view(zs_image));
    ASSERT_TRUE(zs);
    auto zr = uboot::decompress_image(*zs, sink(), work.get());
    ASSERT_TRUE(zr);
    EXPECT_EQ(text(out, zr->produced), zstd_text);
    EXPECT_EQ(uboot::decompress_image(*zs, sink(), small_work.get()).error(), error::unsupported_operation);

    const bytes raw_image = make(bytes{'r', 'a', 'w'}, uboot::compression::none);
    auto raw = uboot::try_parse_image(view(raw_image));
    ASSERT_TRUE(raw);
    auto rr = uboot::decompress_image(*raw, sink(), work.get());
    ASSERT_TRUE(rr);
    EXPECT_EQ(text(out, rr->produced), "raw");

    // The header says gzip but the payload is LZ4; and a format structo cannot decode.
    const bytes mismatch = make(lz4_frame("x"), uboot::compression::gzip);
    EXPECT_EQ(uboot::decompress_image(uboot::try_parse_image(view(mismatch)).value(), sink(), work.get()).error(),
              error::bad_message);
    const bytes lzma = make(bytes{0x5D, 0, 0, 0x80, 0}, uboot::compression::lzma);
    EXPECT_EQ(uboot::decompress_image(uboot::try_parse_image(view(lzma)).value(), sink(), work.get()).error(),
              error::unsupported_operation);

    EXPECT_EQ(uboot::fit_payload_format("gzip"), boot::payload_format::gzip);
    EXPECT_EQ(uboot::fit_payload_format("lz4"), boot::payload_format::lz4_frame);
    EXPECT_EQ(uboot::fit_payload_format("none"), boot::payload_format::unknown);
    EXPECT_EQ(uboot::payload_format_of(uboot::compression::zstd), boot::payload_format::zstd);
  }
}

} // namespace
