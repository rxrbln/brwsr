// Image codec facade delegating raster image decoding to krnl/lib/media/image.h
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/image.h"
#include "gfx/svg.h"
#include "gfx/webp_anim.h"

#include "abi/endian.h"
#include "core/memory_profile.h"
#include "core/thread_pool.h"
#include "media/image.h"
#include "media/video.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace brwsr {

namespace {

constexpr uint64_t kMaxDecodedImagePixels = 64ULL * 1024ULL * 1024ULL; // 64 MP = 256 MiB RGBA8
constexpr uint32_t kMaxAvifGridDim = 64u;
constexpr uint32_t kMaxAvifGridTiles = 256u;

bool check_decoded_image_dims(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || w > 16384u || h > 16384u) return false;
    const uint64_t pixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    if (pixels > kMaxDecodedImagePixels) return false;
    const uint64_t bytes = pixels * 4ULL;
    if (bytes > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) return false;
    return true;
}

#ifndef BRWSR_KRNL
std::mutex g_retired_image_ids_mu;
#endif
std::vector<uint64_t>* g_retired_image_ids = nullptr;

void reset_anim_state(Image& out);

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

struct IsoBox {
    uint32_t type = 0;
    size_t   payload_off = 0;
    size_t   payload_len = 0;
    size_t   next_off = 0;
};

bool read_iso_box(const uint8_t* data, size_t start, size_t end, IsoBox& out) {
    if (start + 8u > end) return false;
    uint32_t sz32 = abi::rd_be32(data + start);
    uint32_t type = abi::rd_be32(data + start + 4u);
    uint64_t hdr = 8u;
    uint64_t total = sz32;
    if (sz32 == 1u) {
        if (start + 16u > end) return false;
        total = abi::rd_be64(data + start + 8u);
        hdr = 16u;
    } else if (sz32 == 0u) {
        total = end - start;
    }
    if (total < hdr || total > end - start) return false;
    out.type = type;
    out.payload_off = start + static_cast<size_t>(hdr);
    out.payload_len = static_cast<size_t>(total - hdr);
    out.next_off = start + static_cast<size_t>(total);
    return true;
}

bool is_avif_ftyp(const uint8_t* data, size_t len) {
    IsoBox box;
    if (!read_iso_box(data, 0, len, box) || box.type != fourcc('f','t','y','p') || box.payload_len < 8u)
        return false;
    auto matches = [](uint32_t b) {
        return b == fourcc('a','v','i','f') || b == fourcc('a','v','i','s') ||
               b == fourcc('m','i','f','1') || b == fourcc('m','i','a','f');
    };
    uint32_t major = abi::rd_be32(data + box.payload_off);
    if (matches(major)) return true;
    for (size_t p = box.payload_off + 8u; p + 4u <= box.next_off; p += 4u) {
        if (matches(abi::rd_be32(data + p))) return true;
    }
    return false;
}

// Native ISOBMFF AVIF container parser + AV1 still-image decoder (with optional alpha auxC item)
bool decode_avif_internal(const uint8_t* data, size_t len, Image& out) {
    if (!data || len < 16u || !is_avif_ftyp(data, len)) return false;

    struct Extent { uint64_t offset = 0; uint64_t length = 0; bool length_implicit = false; };
    struct ItemLoc {
        uint8_t method = 0; // 0 = file offset, 1 = idat offset
        uint64_t base_offset = 0;
        std::vector<Extent> extents;
    };
    struct PropEntry {
        uint32_t width = 0;
        uint32_t height = 0;
        uint8_t  pixi_channels = 0;
        bool     is_alpha_aux = false;
        bool     has_colr = false;
        uint8_t  colr_cp = 2, colr_tc = 2, colr_mc = 2;
        bool     colr_full_range = false;
        bool     has_irot = false;
        uint8_t  irot_angle = 0; // 0..3 (angle * 90 deg CCW)
        bool     has_imir = false;
        uint8_t  imir_axis = 0;  // 0 = vertical flip (top-to-bottom), 1 = horizontal flip (left-to-right)
        std::vector<uint8_t> av1c;
    };
    struct TransformOp {
        bool is_rot = true; // true = irot, false = imir
        uint8_t param = 0;
    };
    struct ItemProps {
        uint32_t width = 0;
        uint32_t height = 0;
        uint8_t  pixi_channels = 0;
        bool     is_alpha_aux = false;
        bool     has_colr = false;
        uint8_t  colr_cp = 2, colr_tc = 2, colr_mc = 2;
        bool     colr_full_range = false;
        std::vector<TransformOp> transforms;
        std::vector<uint8_t> av1c;
    };
    struct ItemRef {
        uint32_t type = 0;
        uint32_t from_id = 0;
        std::vector<uint32_t> to_ids;
    };

    uint32_t primary_id = 0;
    bool has_primary = false;
    size_t idat_off = 0, idat_len = 0;
    std::unordered_map<uint32_t, uint32_t> item_types;
    std::unordered_map<uint32_t, ItemLoc> item_locs;
    std::unordered_map<uint32_t, ItemProps> item_props;
    std::vector<PropEntry> ipco_props;
    std::vector<ItemRef> item_refs;

    auto read_be_n = [&](size_t& p, size_t end, uint8_t nbytes, uint64_t& val) -> bool {
        if (nbytes == 0u) { val = 0; return true; }
        if (p + nbytes > end) return false;
        if (nbytes == 4u) { val = abi::rd_be32(data + p); p += 4u; return true; }
        if (nbytes == 8u) { val = abi::rd_be64(data + p); p += 8u; return true; }
        return false;
    };

    // Locate top-level 'meta' box
    size_t meta_start = 0, meta_end = 0;
    for (size_t pos = 0; pos < len; ) {
        IsoBox box;
        if (!read_iso_box(data, pos, len, box)) break;
        if (box.type == fourcc('m','e','t','a') && box.payload_len >= 4u) {
            meta_start = box.payload_off + 4u; // FullBox version + flags
            meta_end = box.next_off;
            break;
        }
        pos = box.next_off;
    }
    if (meta_start == 0 || meta_start >= meta_end) return false;

    // Parse children inside 'meta'
    for (size_t pos = meta_start; pos < meta_end; ) {
        IsoBox box;
        if (!read_iso_box(data, pos, meta_end, box)) break;
        const size_t p0 = box.payload_off;
        const size_t pe = box.next_off;

        if (box.type == fourcc('p','i','t','m') && box.payload_len >= 6u) {
            uint8_t ver = data[p0];
            if (ver == 0u) {
                primary_id = abi::rd_be16(data + p0 + 4u);
                has_primary = true;
            } else if (box.payload_len >= 8u) {
                primary_id = abi::rd_be32(data + p0 + 4u);
                has_primary = true;
            }
        } else if (box.type == fourcc('i','d','a','t')) {
            idat_off = p0;
            idat_len = box.payload_len;
        } else if (box.type == fourcc('i','i','n','f') && box.payload_len >= 6u) {
            uint8_t ver = data[p0];
            size_t cur = p0 + 4u;
            uint32_t cnt = 0;
            if (ver == 0u) {
                if (cur + 2u > pe) { pos = box.next_off; continue; }
                cnt = abi::rd_be16(data + cur);
                cur += 2u;
            } else {
                if (cur + 4u > pe) { pos = box.next_off; continue; }
                cnt = abi::rd_be32(data + cur);
                cur += 4u;
            }
            for (uint32_t i = 0; i < cnt && cur < pe; ++i) {
                IsoBox infe;
                if (!read_iso_box(data, cur, pe, infe)) break;
                if (infe.type == fourcc('i','n','f','e') && infe.payload_len >= 12u) {
                    uint8_t iver = data[infe.payload_off];
                    if (iver == 2u) {
                        uint32_t iid = abi::rd_be16(data + infe.payload_off + 4u);
                        uint32_t itype = abi::rd_be32(data + infe.payload_off + 8u);
                        item_types[iid] = itype;
                    } else if (iver == 3u && infe.payload_len >= 14u) {
                        uint32_t iid = abi::rd_be32(data + infe.payload_off + 4u);
                        uint32_t itype = abi::rd_be32(data + infe.payload_off + 10u);
                        item_types[iid] = itype;
                    }
                }
                cur = infe.next_off;
            }
        } else if (box.type == fourcc('i','l','o','c') && box.payload_len >= 8u) {
            uint8_t ver = data[p0];
            uint8_t off_sz = (data[p0 + 4u] >> 4) & 0x0Fu;
            uint8_t len_sz = data[p0 + 4u] & 0x0Fu;
            uint8_t base_sz = (data[p0 + 5u] >> 4) & 0x0Fu;
            uint8_t idx_sz = (ver == 1u || ver == 2u) ? (data[p0 + 5u] & 0x0Fu) : 0u;
            auto valid_sz = [](uint8_t s) { return s == 0u || s == 4u || s == 8u; };
            if (valid_sz(off_sz) && valid_sz(len_sz) && valid_sz(base_sz) && valid_sz(idx_sz)) {
                size_t cur = p0 + 6u;
                uint32_t cnt = 0;
                bool ok = true;
                if (ver < 2u) {
                    if (cur + 2u > pe) ok = false;
                    else { cnt = abi::rd_be16(data + cur); cur += 2u; }
                } else {
                    if (cur + 4u > pe) ok = false;
                    else { cnt = abi::rd_be32(data + cur); cur += 4u; }
                }
                for (uint32_t i = 0; ok && i < cnt; ++i) {
                    uint32_t iid = 0;
                    if (ver < 2u) {
                        if (cur + 2u > pe) { ok = false; break; }
                        iid = abi::rd_be16(data + cur);
                        cur += 2u;
                    } else {
                        if (cur + 4u > pe) { ok = false; break; }
                        iid = abi::rd_be32(data + cur);
                        cur += 4u;
                    }
                    ItemLoc loc;
                    if (ver == 1u || ver == 2u) {
                        if (cur + 2u > pe) { ok = false; break; }
                        loc.method = static_cast<uint8_t>(abi::rd_be16(data + cur) & 0x0Fu);
                        cur += 2u;
                    }
                    if (cur + 2u > pe) { ok = false; break; }
                    cur += 2u; // data_reference_index
                    if (!read_be_n(cur, pe, base_sz, loc.base_offset)) { ok = false; break; }
                    if (cur + 2u > pe) { ok = false; break; }
                    uint16_t ext_cnt = abi::rd_be16(data + cur);
                    cur += 2u;
                    loc.extents.reserve(ext_cnt);
                    for (uint16_t e = 0; e < ext_cnt; ++e) {
                        uint64_t dummy_idx = 0, eoff = 0, elen = 0;
                        if (!read_be_n(cur, pe, idx_sz, dummy_idx) ||
                            !read_be_n(cur, pe, off_sz, eoff) ||
                            !read_be_n(cur, pe, len_sz, elen)) {
                            ok = false;
                            break;
                        }
                        loc.extents.push_back({eoff, elen, len_sz == 0u});
                    }
                    if (ok) item_locs[iid] = std::move(loc);
                }
            }
        } else if (box.type == fourcc('i','r','e','f') && box.payload_len >= 4u) {
            uint8_t ver = data[p0];
            size_t cur = p0 + 4u;
            while (cur < pe) {
                IsoBox refb;
                if (!read_iso_box(data, cur, pe, refb)) break;
                size_t rp = refb.payload_off;
                size_t re = refb.next_off;
                ItemRef ir;
                ir.type = refb.type;
                bool rok = true;
                if (ver == 0u) {
                    if (rp + 4u > re) rok = false;
                    else {
                        ir.from_id = abi::rd_be16(data + rp);
                        uint16_t rcnt = abi::rd_be16(data + rp + 2u);
                        rp += 4u;
                        for (uint16_t k = 0; k < rcnt && rp + 2u <= re; ++k, rp += 2u)
                            ir.to_ids.push_back(abi::rd_be16(data + rp));
                    }
                } else {
                    if (rp + 6u > re) rok = false;
                    else {
                        ir.from_id = abi::rd_be32(data + rp);
                        uint16_t rcnt = abi::rd_be16(data + rp + 4u);
                        rp += 6u;
                        for (uint16_t k = 0; k < rcnt && rp + 4u <= re; ++k, rp += 4u)
                            ir.to_ids.push_back(abi::rd_be32(data + rp));
                    }
                }
                if (rok) item_refs.push_back(std::move(ir));
                cur = refb.next_off;
            }
        } else if (box.type == fourcc('i','p','r','p')) {
            for (size_t cur = p0; cur < pe; ) {
                IsoBox sub;
                if (!read_iso_box(data, cur, pe, sub)) break;
                if (sub.type == fourcc('i','p','c','o')) {
                    for (size_t pc = sub.payload_off; pc < sub.next_off; ) {
                        IsoBox pb;
                        if (!read_iso_box(data, pc, sub.next_off, pb)) break;
                        PropEntry pe_ent;
                        if (pb.type == fourcc('i','s','p','e') && pb.payload_len >= 12u) {
                            pe_ent.width = abi::rd_be32(data + pb.payload_off + 4u);
                            pe_ent.height = abi::rd_be32(data + pb.payload_off + 8u);
                        } else if (pb.type == fourcc('p','i','x','i') && pb.payload_len >= 5u) {
                            pe_ent.pixi_channels = data[pb.payload_off + 4u];
                        } else if (pb.type == fourcc('a','v','1','C') && pb.payload_len >= 4u) {
                            pe_ent.av1c.assign(data + pb.payload_off, data + pb.next_off);
                        } else if (pb.type == fourcc('c','o','l','r') && pb.payload_len >= 11u &&
                                   abi::rd_be32(data + pb.payload_off) == fourcc('n','c','l','x')) {
                            pe_ent.has_colr = true;
                            pe_ent.colr_cp = static_cast<uint8_t>(abi::rd_be16(data + pb.payload_off + 4u) & 0xFFu);
                            pe_ent.colr_tc = static_cast<uint8_t>(abi::rd_be16(data + pb.payload_off + 6u) & 0xFFu);
                            pe_ent.colr_mc = static_cast<uint8_t>(abi::rd_be16(data + pb.payload_off + 8u) & 0xFFu);
                            pe_ent.colr_full_range = (data[pb.payload_off + 10u] & 0x80u) != 0;
                        } else if (pb.type == fourcc('i','r','o','t') && pb.payload_len >= 1u) {
                            pe_ent.has_irot = true;
                            pe_ent.irot_angle = static_cast<uint8_t>(data[pb.payload_off] & 3u);
                        } else if (pb.type == fourcc('i','m','i','r') && pb.payload_len >= 1u) {
                            pe_ent.has_imir = true;
                            pe_ent.imir_axis = static_cast<uint8_t>(data[pb.payload_off] & 1u);
                        } else if (pb.type == fourcc('a','u','x','C') && pb.payload_len > 4u) {
                            const char* s = reinterpret_cast<const char*>(data + pb.payload_off + 4u);
                            size_t slen = 0;
                            const size_t max_s = pb.payload_len - 4u;
                            while (slen < max_s && s[slen] != '\0') ++slen;
                            if (std::string_view(s, slen) == "urn:mpeg:mpegB:cicp:systems:auxiliary:alpha")
                                pe_ent.is_alpha_aux = true;
                        }
                        ipco_props.push_back(std::move(pe_ent));
                        pc = pb.next_off;
                    }
                } else if (sub.type == fourcc('i','p','m','a') && sub.payload_len >= 8u) {
                    uint8_t ver = data[sub.payload_off];
                    uint32_t flags = (static_cast<uint32_t>(data[sub.payload_off + 1u]) << 16) |
                                     (static_cast<uint32_t>(data[sub.payload_off + 2u]) << 8) |
                                     static_cast<uint32_t>(data[sub.payload_off + 3u]);
                    uint32_t ecnt = abi::rd_be32(data + sub.payload_off + 4u);
                    size_t mp = sub.payload_off + 8u;
                    for (uint32_t e = 0; e < ecnt && mp < sub.next_off; ++e) {
                        uint32_t iid = 0;
                        if (ver < 1u) {
                            if (mp + 2u > sub.next_off) break;
                            iid = abi::rd_be16(data + mp);
                            mp += 2u;
                        } else {
                            if (mp + 4u > sub.next_off) break;
                            iid = abi::rd_be32(data + mp);
                            mp += 4u;
                        }
                        if (mp >= sub.next_off) break;
                        uint8_t acnt = data[mp++];
                        auto& dst_p = item_props[iid];
                        for (uint8_t a = 0; a < acnt; ++a) {
                            uint16_t pidx = 0;
                            if (flags & 1u) {
                                if (mp + 2u > sub.next_off) break;
                                pidx = static_cast<uint16_t>(abi::rd_be16(data + mp) & 0x7FFFu);
                                mp += 2u;
                            } else {
                                if (mp >= sub.next_off) break;
                                pidx = static_cast<uint16_t>(data[mp++] & 0x7Fu);
                            }
                            if (pidx >= 1u && pidx <= ipco_props.size()) {
                                const auto& src_p = ipco_props[pidx - 1u];
                                if (src_p.width > 0 && src_p.height > 0) {
                                    dst_p.width = src_p.width;
                                    dst_p.height = src_p.height;
                                }
                                if (src_p.pixi_channels > 0) dst_p.pixi_channels = src_p.pixi_channels;
                                if (src_p.is_alpha_aux) dst_p.is_alpha_aux = true;
                                if (src_p.has_colr) {
                                    dst_p.has_colr = true;
                                    dst_p.colr_cp = src_p.colr_cp;
                                    dst_p.colr_tc = src_p.colr_tc;
                                    dst_p.colr_mc = src_p.colr_mc;
                                    dst_p.colr_full_range = src_p.colr_full_range;
                                }
                                if (src_p.has_irot) dst_p.transforms.push_back({true, src_p.irot_angle});
                                if (src_p.has_imir) dst_p.transforms.push_back({false, src_p.imir_axis});
                                if (!src_p.av1c.empty()) dst_p.av1c = src_p.av1c;
                            }
                        }
                    }
                }
                cur = sub.next_off;
            }
        }
        pos = box.next_off;
    }

    // Fallback to first 'av01' or 'grid' item if pitm was omitted
    if (!has_primary) {
        for (const auto& kv : item_types) {
            if (kv.second == fourcc('a','v','0','1') || kv.second == fourcc('g','r','i','d')) {
                primary_id = kv.first;
                has_primary = true;
                break;
            }
        }
    }
    if (!has_primary) return false;
    auto tit = item_types.find(primary_id);
    if (tit != item_types.end() &&
        tit->second != fourcc('a','v','0','1') &&
        tit->second != fourcc('g','r','i','d')) {
        return false;
    }

    auto extract_item = [&](uint32_t iid, std::vector<uint8_t>& bytes) -> bool {
        bytes.clear();
        auto lit = item_locs.find(iid);
        if (lit == item_locs.end() || lit->second.extents.empty()) return false;
        const auto& loc = lit->second;
        if (loc.method > 1u) return false;
        const size_t base_start = (loc.method == 1u) ? idat_off : 0u;
        const size_t base_limit = (loc.method == 1u) ? (idat_off + idat_len) : len;
        if (base_start > len || base_limit > len) return false;
        for (const auto& ext : loc.extents) {
            if (loc.base_offset > base_limit - base_start) return false;
            uint64_t rel = loc.base_offset + ext.offset;
            if (rel > base_limit - base_start) return false;
            size_t abs_off = base_start + static_cast<size_t>(rel);
            size_t avail = base_limit - abs_off;
            size_t elen = ext.length_implicit ? avail : static_cast<size_t>(ext.length);
            if (!ext.length_implicit && ext.length > avail) return false;
            bytes.insert(bytes.end(), data + abs_off, data + abs_off + elen);
        }
        return !bytes.empty();
    };

    auto decode_av1_item = [&](uint32_t iid, media::VideoFrame& vf, const ItemProps* inherit_colr) -> bool {
        std::vector<uint8_t> payload;
        if (!extract_item(iid, payload)) return false;
        media::StreamInfo st;
        st.type = media::MediaType::Video;
        st.codec = media::CodecId::Av1;
        media::Av1VideoDecoder dec;
        auto pit = item_props.find(iid);
        if (pit != item_props.end()) {
            st.width = pit->second.width;
            st.height = pit->second.height;
            st.extradata = pit->second.av1c;
            if (pit->second.has_colr) {
                dec.set_container_color_config(pit->second.colr_cp, pit->second.colr_tc,
                                               pit->second.colr_mc, pit->second.colr_full_range);
            } else if (inherit_colr && inherit_colr->has_colr) {
                dec.set_container_color_config(inherit_colr->colr_cp, inherit_colr->colr_tc,
                                               inherit_colr->colr_mc, inherit_colr->colr_full_range);
            }
        } else if (inherit_colr && inherit_colr->has_colr) {
            dec.set_container_color_config(inherit_colr->colr_cp, inherit_colr->colr_tc,
                                           inherit_colr->colr_mc, inherit_colr->colr_full_range);
        }
        if (!dec.open(st)) return false;
        media::Packet pkt;
        pkt.keyframe = true;
        pkt.data = std::move(payload);
        return dec.decode(pkt, vf) && vf.valid();
    };

    // Decode either a single 'av01' item or an ISO/IEC 23008-12 'grid' derived image
    auto decode_item_frame = [&](uint32_t iid, media::VideoFrame& vf) -> bool {
        auto it = item_types.find(iid);
        const bool is_grid = (it != item_types.end() && it->second == fourcc('g','r','i','d'));
        if (!is_grid) return decode_av1_item(iid, vf, nullptr);

        std::vector<uint8_t> gpay;
        if (!extract_item(iid, gpay) || gpay.size() < 8u || gpay[0] != 0u) return false;
        const bool field32 = (gpay[1] & 1u) != 0u;
        const uint32_t rows = static_cast<uint32_t>(gpay[2]) + 1u;
        const uint32_t cols = static_cast<uint32_t>(gpay[3]) + 1u;
        if (rows == 0 || cols == 0 || rows > kMaxAvifGridDim || cols > kMaxAvifGridDim ||
            static_cast<uint64_t>(rows) * static_cast<uint64_t>(cols) > kMaxAvifGridTiles) {
            return false;
        }
        uint32_t gw = 0, gh = 0;
        if (field32) {
            if (gpay.size() < 12u) return false;
            gw = abi::rd_be32(gpay.data() + 4u);
            gh = abi::rd_be32(gpay.data() + 8u);
        } else {
            gw = abi::rd_be16(gpay.data() + 4u);
            gh = abi::rd_be16(gpay.data() + 6u);
        }
        if (!check_decoded_image_dims(gw, gh)) return false;

        std::vector<uint32_t> tile_ids;
        for (const auto& ir : item_refs) {
            if (ir.type == fourcc('d','i','m','g') && ir.from_id == iid) {
                tile_ids.insert(tile_ids.end(), ir.to_ids.begin(), ir.to_ids.end());
            }
        }
        const uint64_t expected_tiles = static_cast<uint64_t>(rows) * static_cast<uint64_t>(cols);
        if (tile_ids.size() != static_cast<size_t>(expected_tiles)) return false;

        const ItemProps* gprops = nullptr;
        auto gpit = item_props.find(iid);
        if (gpit != item_props.end()) gprops = &gpit->second;

        const uint64_t total_rgba_bytes = static_cast<uint64_t>(gw) * static_cast<uint64_t>(gh) * 4ULL;
        vf.width = gw;
        vf.height = gh;
        vf.format = media::PixelFormat::Rgba8;
        vf.rgba.assign(static_cast<size_t>(total_rgba_bytes), 0);

        const size_t ntiles = tile_ids.size();
        if (ntiles > 1u) {
            std::vector<media::VideoFrame> decoded(ntiles);
            std::atomic<bool> any_fail{false};
            global_thread_pool().parallel_for(ntiles, [&](size_t idx) {
                if (any_fail.load(std::memory_order_relaxed)) return;
                if (!decode_av1_item(tile_ids[idx], decoded[idx], gprops)) {
                    any_fail.store(true, std::memory_order_relaxed);
                }
            });
            if (any_fail.load(std::memory_order_relaxed)) return false;

            const uint32_t tile_w = decoded[0].width;
            const uint32_t tile_h = decoded[0].height;
            if (tile_w == 0 || tile_h == 0) return false;
            for (uint32_t r = 0; r < rows; ++r) {
                for (uint32_t c = 0; c < cols; ++c) {
                    const auto& tvf = decoded[static_cast<size_t>(r) * cols + c];
                    const uint64_t tvf_need = static_cast<uint64_t>(tvf.width) * static_cast<uint64_t>(tvf.height) * 4ULL;
                    if (tvf.width == 0 || tvf.height == 0 || tvf.rgba.size() < tvf_need) return false;
                    const uint64_t dst_x0 = static_cast<uint64_t>(c) * static_cast<uint64_t>(tile_w);
                    const uint64_t dst_y0 = static_cast<uint64_t>(r) * static_cast<uint64_t>(tile_h);
                    if (dst_x0 >= gw || dst_y0 >= gh) continue;
                    const uint64_t copy_w = std::min<uint64_t>(tvf.width, static_cast<uint64_t>(gw) - dst_x0);
                    const uint64_t copy_h = std::min<uint64_t>(tvf.height, static_cast<uint64_t>(gh) - dst_y0);
                    const size_t row_bytes = static_cast<size_t>(copy_w * 4ULL);
                    for (uint64_t y = 0; y < copy_h; ++y) {
                        const size_t dst_off = static_cast<size_t>(((dst_y0 + y) * static_cast<uint64_t>(gw) + dst_x0) * 4ULL);
                        const size_t src_off = static_cast<size_t>(y * static_cast<uint64_t>(tvf.width) * 4ULL);
                        if (dst_off + row_bytes > vf.rgba.size() || src_off + row_bytes > tvf.rgba.size()) return false;
                        std::memcpy(vf.rgba.data() + dst_off, tvf.rgba.data() + src_off, row_bytes);
                    }
                }
            }
        } else {
            media::VideoFrame tvf;
            if (!decode_av1_item(tile_ids[0], tvf, gprops)) return false;
            const uint64_t tvf_need = static_cast<uint64_t>(tvf.width) * static_cast<uint64_t>(tvf.height) * 4ULL;
            if (tvf.width == 0 || tvf.height == 0 || tvf.rgba.size() < tvf_need) return false;
            const uint64_t copy_w = std::min<uint64_t>(tvf.width, gw);
            const uint64_t copy_h = std::min<uint64_t>(tvf.height, gh);
            const size_t row_bytes = static_cast<size_t>(copy_w * 4ULL);
            for (uint64_t y = 0; y < copy_h; ++y) {
                const size_t dst_off = static_cast<size_t>(y * static_cast<uint64_t>(gw) * 4ULL);
                const size_t src_off = static_cast<size_t>(y * static_cast<uint64_t>(tvf.width) * 4ULL);
                if (dst_off + row_bytes > vf.rgba.size() || src_off + row_bytes > tvf.rgba.size()) return false;
                std::memcpy(vf.rgba.data() + dst_off, tvf.rgba.data() + src_off, row_bytes);
            }
        }
        return vf.valid();
    };

    media::VideoFrame color_vf;
    if (!decode_item_frame(primary_id, color_vf)) return false;
    if (!check_decoded_image_dims(color_vf.width, color_vf.height)) return false;
    const uint64_t color_need = static_cast<uint64_t>(color_vf.width) * static_cast<uint64_t>(color_vf.height) * 4ULL;
    if (color_vf.rgba.size() < color_need) return false;

    uint32_t out_w = color_vf.width;
    uint32_t out_h = color_vf.height;
    auto ppit = item_props.find(primary_id);
    if (ppit != item_props.end() && ppit->second.width > 0 && ppit->second.height > 0 &&
        ppit->second.width <= color_vf.width && ppit->second.height <= color_vf.height) {
        out_w = ppit->second.width;
        out_h = ppit->second.height;
    }
    if (!check_decoded_image_dims(out_w, out_h)) return false;

    reset_anim_state(out);
    out.width = static_cast<int>(out_w);
    out.height = static_cast<int>(out_h);
    if (out_w == color_vf.width && out_h == color_vf.height) {
        out.rgba = std::move(color_vf.rgba);
    } else {
        out.rgba.resize(static_cast<size_t>(out_w) * out_h * 4u);
        for (uint32_t y = 0; y < out_h; ++y) {
            std::memcpy(out.rgba.data() + static_cast<size_t>(y) * out_w * 4u,
                        color_vf.rgba.data() + static_cast<size_t>(y) * color_vf.width * 4u,
                        static_cast<size_t>(out_w) * 4u);
        }
    }

    // Optional alpha auxiliary item: iref 'auxl' (from alpha -> to primary) + auxC alpha URN
    uint32_t alpha_id = 0;
    bool has_alpha = false;
    for (const auto& ir : item_refs) {
        if (ir.type != fourcc('a','u','x','l')) continue;
        for (uint32_t tid : ir.to_ids) {
            if (tid == primary_id) {
                auto apit = item_props.find(ir.from_id);
                if (apit != item_props.end() && apit->second.is_alpha_aux) {
                    alpha_id = ir.from_id;
                    has_alpha = true;
                    break;
                }
            }
        }
        if (has_alpha) break;
    }

    if (has_alpha) {
        media::VideoFrame alpha_vf;
        if (decode_item_frame(alpha_id, alpha_vf)) {
            const uint64_t alpha_need = static_cast<uint64_t>(alpha_vf.width) * static_cast<uint64_t>(alpha_vf.height) * 4ULL;
            if (alpha_vf.width > 0 && alpha_vf.height > 0 && alpha_vf.rgba.size() >= alpha_need) {
                bool premul = false;
                for (const auto& ir : item_refs) {
                    if (ir.type == fourcc('p','r','e','m') && ir.from_id == primary_id) {
                        for (uint32_t tid : ir.to_ids) {
                            if (tid == alpha_id) { premul = true; break; }
                        }
                    }
                }
                const uint32_t cw = std::min(out_w, alpha_vf.width);
                const uint32_t ch = std::min(out_h, alpha_vf.height);
                for (uint32_t y = 0; y < ch; ++y) {
                    uint8_t* dst = out.rgba.data() + static_cast<size_t>(y) * out_w * 4u;
                    const uint8_t* asrc = alpha_vf.rgba.data() + static_cast<size_t>(y) * alpha_vf.width * 4u;
                    for (uint32_t x = 0; x < cw; ++x) {
                        uint8_t a = asrc[x * 4u];
                        dst[x * 4u + 3u] = a;
                        if (premul && a > 0 && a < 255) {
                            dst[x * 4u + 0u] = static_cast<uint8_t>(std::min<uint32_t>(255u, (static_cast<uint32_t>(dst[x * 4u + 0u]) * 255u + a / 2u) / a));
                            dst[x * 4u + 1u] = static_cast<uint8_t>(std::min<uint32_t>(255u, (static_cast<uint32_t>(dst[x * 4u + 1u]) * 255u + a / 2u) / a));
                            dst[x * 4u + 2u] = static_cast<uint8_t>(std::min<uint32_t>(255u, (static_cast<uint32_t>(dst[x * 4u + 2u]) * 255u + a / 2u) / a));
                        }
                    }
                }
            }
        }
    }

    // Apply transformative properties (irot, imir) in ipma order
    if (ppit != item_props.end() && !ppit->second.transforms.empty()) {
        for (const auto& op : ppit->second.transforms) {
            const uint32_t cur_w = static_cast<uint32_t>(out.width);
            const uint32_t cur_h = static_cast<uint32_t>(out.height);
            if (op.is_rot) {
                const uint8_t ang = op.param & 3u;
                if (ang == 0u) continue;
                const uint32_t nw = (ang & 1u) ? cur_h : cur_w;
                const uint32_t nh = (ang & 1u) ? cur_w : cur_h;
                std::vector<uint8_t> rot(static_cast<size_t>(nw) * nh * 4u);
                for (uint32_t y = 0; y < cur_h; ++y) {
                    for (uint32_t x = 0; x < cur_w; ++x) {
                        uint32_t dx = x, dy = y;
                        if (ang == 1u) { dx = y; dy = cur_w - 1u - x; }          // 90 deg CCW
                        else if (ang == 2u) { dx = cur_w - 1u - x; dy = cur_h - 1u - y; } // 180 deg
                        else { dx = cur_h - 1u - y; dy = x; }                    // 270 deg CCW
                        std::memcpy(rot.data() + (static_cast<size_t>(dy) * nw + dx) * 4u,
                                    out.rgba.data() + (static_cast<size_t>(y) * cur_w + x) * 4u, 4u);
                    }
                }
                out.width = static_cast<int>(nw);
                out.height = static_cast<int>(nh);
                out.rgba = std::move(rot);
            } else {
                std::vector<uint8_t> mir(out.rgba.size());
                for (uint32_t y = 0; y < cur_h; ++y) {
                    for (uint32_t x = 0; x < cur_w; ++x) {
                        const uint32_t dx = (op.param == 1u) ? (cur_w - 1u - x) : x;
                        const uint32_t dy = (op.param == 0u) ? (cur_h - 1u - y) : y;
                        std::memcpy(mir.data() + (static_cast<size_t>(dy) * cur_w + dx) * 4u,
                                    out.rgba.data() + (static_cast<size_t>(y) * cur_w + x) * 4u, 4u);
                    }
                }
                out.rgba = std::move(mir);
            }
        }
    }

    return out.valid();
}

void reset_anim_state(Image& out) {
    if (out.image_id != 0) {
        retire_image_id(out.image_id);
    }
    if (out.gl_tex_id != 0) {
        retire_gl_texture(out.gl_tex_id);
        out.gl_tex_id = 0;
    }
    out.external_gl_tex_id = 0;
    out.external_gl_flip_y = false;
    out.image_id = next_unique_image_id();
    out.content_version.store(1u, std::memory_order_relaxed);
    out.frames.clear();
    out.loop_count = 0;
    out.current_frame.store(0u, std::memory_order_relaxed);
    out.completed_loops = 0;
    out.anim_elapsed_ms = 0.0;
    out.anim_version.store(0u, std::memory_order_relaxed);
    out.gl_tex_version = 0;
    out.gl_mip_version = 0;
    out.has_deferred_svg.store(false, std::memory_order_relaxed);
    out.deferred_svg.reset();
    out.forget_encoded();
}

size_t compute_anim_frame_cap(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return 4096u;
    const size_t budget = std::max<size_t>(4u * 1024u * 1024u, active_memory_profile().image_cache_bytes / 2u);
    const uint64_t frame_bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ULL;
    if (frame_bytes == 0) return 4096u;
    const uint64_t cap = budget / frame_bytes;
    return static_cast<size_t>(std::clamp<uint64_t>(cap, 1ULL, 4096ULL));
}

bool from_media_frame(media::ImageFrame&& src, Image& out) {
    if (!src.valid() || src.format != media::PixelFormat::Rgba8) return false;
    if (!check_decoded_image_dims(src.width, src.height)) return false;
    reset_anim_state(out);
    out.width = static_cast<int>(src.width);
    out.height = static_cast<int>(src.height);
    out.rgba = std::move(src.pixels);
    return true;
}

bool from_usr_rgba(usr::ImageRgba&& src, Image& out) {
    if (!src.valid() || src.width <= 0 || src.height <= 0) return false;
    if (!check_decoded_image_dims(static_cast<uint32_t>(src.width), static_cast<uint32_t>(src.height))) return false;
    reset_anim_state(out);
    out.width = src.width;
    out.height = src.height;
    out.rgba = std::move(src.rgba);
    return true;
}

} // namespace

void retire_image_id(uint64_t image_id) {
    if (image_id == 0) return;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_retired_image_ids_mu);
#endif
    if (!g_retired_image_ids) g_retired_image_ids = new std::vector<uint64_t>();
    g_retired_image_ids->push_back(image_id);
}

void drain_retired_image_ids(std::vector<uint64_t>& out) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_retired_image_ids_mu);
#endif
    if (!g_retired_image_ids || g_retired_image_ids->empty()) return;
    out.insert(out.end(), g_retired_image_ids->begin(), g_retired_image_ids->end());
    g_retired_image_ids->clear();
}

bool decode_png(const uint8_t* data, size_t len, Image& out) {
    size_t max_frames = 0u;
    if (data && len >= 24 && std::memcmp(data + 12, "IHDR", 4) == 0) {
        const uint32_t pw = abi::rd_be32(data + 16);
        const uint32_t ph = abi::rd_be32(data + 20);
        if (!check_decoded_image_dims(pw, ph)) return false;
        max_frames = compute_anim_frame_cap(pw, ph);
    }
    std::vector<usr::PngFrame> frames;
    uint32_t loop_count = 0;
    if (!usr::decode_apng_frames(data, len, frames, loop_count, max_frames) || frames.empty() || !frames[0].image.valid()) {
        return false;
    }
    reset_anim_state(out);
    out.width = frames[0].image.width;
    out.height = frames[0].image.height;
    if (frames.size() > 1u) {
        const size_t cap = compute_anim_frame_cap(static_cast<uint32_t>(out.width), static_cast<uint32_t>(out.height));
        out.loop_count = loop_count;
        out.frames.reserve(std::min(frames.size(), cap));
        for (auto& f : frames) {
            if (out.frames.size() >= cap) break;
            if (f.image.width == out.width && f.image.height == out.height && f.image.valid()) {
                uint32_t d = f.delay_ms < 10u ? 10u : f.delay_ms;
                out.frames.push_back({std::move(f.image.rgba), d});
            }
        }
        if (out.frames.size() <= 1u) {
            if (!out.frames.empty()) out.rgba = std::move(out.frames[0].rgba);
            out.frames.clear();
        } else {
            out.rgba = out.frames[0].rgba;
        }
    } else {
        out.rgba = std::move(frames[0].image.rgba);
    }
    return out.valid();
}

bool decode_jpeg(const uint8_t* data, size_t len, Image& out) {
    usr::ImageRgba tmp;
    return usr::decode_jpeg(data, len, tmp) && from_usr_rgba(std::move(tmp), out);
}

bool decode_jxl(const uint8_t* data, size_t len, Image& out) {
    size_t max_frames = 0u;
    usr::JxlInfo jinfo;
    if (usr::probe_jxl(data, len, jinfo) && jinfo.width > 0 && jinfo.height > 0) {
        if (!check_decoded_image_dims(jinfo.width, jinfo.height)) return false;
        max_frames = jinfo.has_animation ? compute_anim_frame_cap(jinfo.width, jinfo.height) : 1u;
    }
    std::vector<usr::JxlFrame> frames;
    if (!usr::decode_jxl_frames(data, len, frames, max_frames) || frames.empty() || !frames[0].image.valid()) {
        return false;
    }
    if (frames[0].image.width <= 0 || frames[0].image.height <= 0 ||
        !check_decoded_image_dims(static_cast<uint32_t>(frames[0].image.width),
                                  static_cast<uint32_t>(frames[0].image.height))) {
        return false;
    }
    reset_anim_state(out);
    out.width = frames[0].image.width;
    out.height = frames[0].image.height;
    if (frames.size() > 1u) {
        const size_t cap = compute_anim_frame_cap(static_cast<uint32_t>(out.width), static_cast<uint32_t>(out.height));
        out.loop_count = 0;
        out.frames.reserve(std::min(frames.size(), cap));
        for (auto& f : frames) {
            if (out.frames.size() >= cap) break;
            if (f.image.width == out.width && f.image.height == out.height && f.image.valid()) {
                uint32_t d = f.duration_ms < 10u ? 10u : f.duration_ms;
                out.frames.push_back({std::move(f.image.rgba), d});
            }
        }
        if (out.frames.size() <= 1u) {
            if (!out.frames.empty()) out.rgba = std::move(out.frames[0].rgba);
            out.frames.clear();
        } else {
            out.rgba = out.frames[0].rgba;
        }
    } else {
        out.rgba = std::move(frames[0].image.rgba);
    }
    return out.valid();
}

bool decode_gif(const uint8_t* data, size_t len, Image& out) {
    size_t max_frames = 0u;
    if (data && len >= 10) {
        const uint32_t gw = abi::rd_le16(data + 6);
        const uint32_t gh = abi::rd_le16(data + 8);
        if (!check_decoded_image_dims(gw, gh)) return false;
        max_frames = compute_anim_frame_cap(gw, gh);
    }
    std::vector<usr::GifFrame> frames;
    uint32_t loop_count = 0;
    if (!usr::decode_gif_frames(data, len, frames, loop_count, max_frames) || frames.empty() || !frames[0].image.valid()) {
        return false;
    }
    if (frames[0].image.width <= 0 || frames[0].image.height <= 0 ||
        !check_decoded_image_dims(static_cast<uint32_t>(frames[0].image.width),
                                  static_cast<uint32_t>(frames[0].image.height))) {
        return false;
    }
    reset_anim_state(out);
    out.width = frames[0].image.width;
    out.height = frames[0].image.height;
    if (frames.size() > 1u) {
        const size_t cap = compute_anim_frame_cap(static_cast<uint32_t>(out.width), static_cast<uint32_t>(out.height));
        out.loop_count = loop_count;
        out.frames.reserve(std::min(frames.size(), cap));
        for (auto& f : frames) {
            if (out.frames.size() >= cap) break;
            if (f.image.width == out.width && f.image.height == out.height && f.image.valid()) {
                uint32_t d = f.delay_ms < 20u ? 100u : f.delay_ms;
                out.frames.push_back({std::move(f.image.rgba), d});
            }
        }
        if (out.frames.size() <= 1u) {
            if (!out.frames.empty()) out.rgba = std::move(out.frames[0].rgba);
            out.frames.clear();
        } else {
            out.rgba = out.frames[0].rgba;
        }
    } else {
        out.rgba = std::move(frames[0].image.rgba);
    }
    return out.valid();
}

bool decode_webp(const uint8_t* data, size_t len, Image& out) {
    if (decode_webp_animated(data, len, out)) {
        return true;
    }
    usr::ImageRgba tmp;
    return usr::decode_webp(data, len, tmp) && from_usr_rgba(std::move(tmp), out);
}

bool decode_bmp(const uint8_t* data, size_t len, Image& out) {
    media::ImageFrame tmp;
    return media::decode_bmp(data, len, tmp) && from_media_frame(std::move(tmp), out);
}

bool decode_ppm(const uint8_t* data, size_t len, Image& out) {
    media::ImageFrame tmp;
    return media::decode_pnm(data, len, tmp) && from_media_frame(std::move(tmp), out);
}

bool decode_image(const uint8_t* data, size_t len, Image& out) {
    if (!data || len < 4) return false;
    switch (media::detect_image_codec(data, len)) {
    case media::CodecId::Png:  return decode_png(data, len, out);
    case media::CodecId::Gif:  return decode_gif(data, len, out);
    case media::CodecId::Webp: return decode_webp(data, len, out);
    case media::CodecId::Jxl:  return decode_jxl(data, len, out);
    case media::CodecId::Jpeg: return decode_jpeg(data, len, out);
    case media::CodecId::Bmp:  return decode_bmp(data, len, out);
    case media::CodecId::Pnm:  return decode_ppm(data, len, out);
    default: break;
    }
    // Fast-path ISOBMFF AVIF detection (ftyp + avif/avis/mif1/miaf) before generic fallback probing
    if (len >= 12u && std::memcmp(data + 4, "ftyp", 4) == 0 && is_avif_ftyp(data, len)) {
        return decode_avif_internal(data, len, out);
    }
    // Fast-path standalone SVG magic check (single pass over first 512 bytes only)
    const size_t svg_scan = std::min<size_t>(len, 512u);
    for (size_t i = 0; i + 4u <= svg_scan; ++i) {
        if (data[i] == '<' &&
            (data[i + 1] == 's' || data[i + 1] == 'S') &&
            (data[i + 2] == 'v' || data[i + 2] == 'V') &&
            (data[i + 3] == 'g' || data[i + 3] == 'G')) {
            std::string_view sv(reinterpret_cast<const char*>(data), len);
            const Encoding xml = xml_encoding(sv);
            std::string text;
            sv = decode_view(sv, xml == Encoding::None ? Encoding::Utf8 : xml, text);
            if (decode_svg(sv, 0, 0, Color::rgb(17, 24, 39), out)) {
                auto doc = std::make_shared<SvgDocument>();
                doc->xml = sv;
                doc->has_text = sv.find("<text") != std::string_view::npos || sv.find(":text") != std::string_view::npos;
                out.svg_doc = std::move(doc);
                return true;
            }
            break;
        }
    }
    media::ImageFrame frame;
    if (media::decode_image(data, len, frame)) {
        return from_media_frame(std::move(frame), out);
    }
    return false;
}

bool Image::restore_unlocked() const {
    if (!dropped_unlocked()) return valid_unlocked();
    Image again;
    if (!decode_image(encoded->data(), encoded->size(), again) || again.width != width || again.height != height) return false;
    Image& self = const_cast<Image&>(*this);
    self.rgba = std::move(again.rgba);
    self.count_pixels();
    return valid_unlocked();
}

bool write_png(const std::string& path, int w, int h, const uint8_t* rgba) {
    std::vector<uint8_t> png;
    if (!usr::encode_png_rgba(w, h, rgba, png)) return false;
    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;
    bool ok = std::fwrite(png.data(), 1, png.size(), fp) == png.size();
    std::fclose(fp);
    return ok;
}

bool write_ppm(const std::string& path, int w, int h, const uint8_t* rgba) {
    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;
    std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
    std::vector<uint8_t> row(static_cast<size_t>(w) * 3);
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = rgba + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = s[x * 4 + 0];
            row[x * 3 + 1] = s[x * 4 + 1];
            row[x * 3 + 2] = s[x * 4 + 2];
        }
        std::fwrite(row.data(), 1, row.size(), fp);
    }
    std::fclose(fp);
    return true;
}

bool write_bmp(const std::string& path, int w, int h, const uint8_t* rgba) {
    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;
    const uint32_t row_bytes = (static_cast<uint32_t>(w) * 3 + 3) & ~3u;
    const uint32_t img_bytes = row_bytes * static_cast<uint32_t>(h);
    uint8_t hdr[54]{};
    hdr[0] = 'B'; hdr[1] = 'M';
    abi::wr_le32(hdr + 2, 54 + img_bytes);
    abi::wr_le32(hdr + 10, 54);
    abi::wr_le32(hdr + 14, 40);
    abi::wr_le32(hdr + 18, static_cast<uint32_t>(w));
    abi::wr_le32(hdr + 22, static_cast<uint32_t>(h));
    abi::wr_le16(hdr + 26, 1);
    abi::wr_le16(hdr + 28, 24);
    abi::wr_le32(hdr + 34, img_bytes);
    std::fwrite(hdr, 1, 54, fp);

    std::vector<uint8_t> row(row_bytes, 0);
    for (int y = h - 1; y >= 0; --y) {
        const uint8_t* s = rgba + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = s[x * 4 + 2];
            row[x * 3 + 1] = s[x * 4 + 1];
            row[x * 3 + 2] = s[x * 4 + 0];
        }
        std::fwrite(row.data(), 1, row_bytes, fp);
    }
    std::fclose(fp);
    return true;
}

} // namespace brwsr
