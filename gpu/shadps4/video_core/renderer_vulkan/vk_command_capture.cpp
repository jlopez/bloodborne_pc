// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: command list capture (see vk_command_capture.h). Recording appends to one list under
// a mutex (only while a frame is recorded); a worker thread decodes the packets, sums up the
// frame and writes frame.json once the frame is complete.

#include "video_core/renderer_vulkan/vk_command_capture.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>
#include <magic_enum/magic_enum.hpp>
#include <xxhash.h>

#include "bbport_overlay.h"
#include "common/thread.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/amdgpu/regs.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_draw_pipe.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image.h"
#include <vulkan/vulkan_format_traits.hpp>

namespace Vulkan::CmdCapture {

namespace {

using Clock = std::chrono::steady_clock;

enum class Kind : u8 {
    Submission,
    CmdBuf,
    Packet,
    Command,
    PassBegin,
    PassEnd,
    Draw,
    Dropped,
    Dispatch,
    Copy,
    Barrier,
    Submit,
    GpuWait,
    Present,
};

constexpr const char* KindName(Kind kind) {
    switch (kind) {
    case Kind::Submission:
        return "submission";
    case Kind::CmdBuf:
        return "cmdbuf";
    case Kind::Packet:
        return "packet";
    case Kind::Command:
        return "command";
    case Kind::PassBegin:
        return "pass_begin";
    case Kind::PassEnd:
        return "pass_end";
    case Kind::Draw:
        return "draw";
    case Kind::Dropped:
        return "draw_dropped";
    case Kind::Dispatch:
        return "dispatch";
    case Kind::Copy:
        return "copy";
    case Kind::Barrier:
        return "barrier";
    case Kind::Submit:
        return "submit";
    case Kind::GpuWait:
        return "gpu_wait";
    case Kind::Present:
        return "present";
    }
    return "?";
}

struct Event {
    u32 id = 0;
    Kind kind{};
    u32 cause = 0;
    u32 parent = 0;
    u64 t_ns = 0;
    std::string thread;
    std::string context;
    std::string fields; ///< JSON members, each starting with a comma
    // Packets: decoded at write time.
    std::vector<u32> words;
    u32 num_words = 0;
    u64 guest = 0;
    u32 index = 0;
    s32 queue = 0;
    // For the summary.
    const char* label = nullptr; ///< pass end reason, copy op, drop reason
    u64 bytes = 0;
    u64 value = 0; ///< wait ns
    u32 pass = 0;  ///< passes: index into passes
};

struct Attachment {
    const char* role; ///< "color", "depth", "stencil"
    u32 slot;
    u64 view;
    u32 load_op, store_op;
    u32 bytes_per_pixel; ///< 0: format unknown
    u32 samples;
};

struct Pass {
    u32 begin = 0, end = 0; ///< event ids
    const char* scheduler = "";
    u32 width = 0, height = 0, layers = 1;
    std::vector<Attachment> attachments;
    u32 draws = 0;
    const char* end_reason = nullptr;
    u32 end_cause = 0;
    bool same_targets = false;
};

struct Pending {
    std::vector<Target> colors;
    Target depth;
    bool valid = false;
};

// Under `mutex` while recording; the writer owns them after.
std::mutex mutex;
std::vector<Event> events;
std::vector<Pass> passes;
std::unordered_map<const Scheduler*, u32> open_pass; ///< scheduler -> index in passes + 1
std::unordered_map<const Scheduler*, u32> last_pass; ///< scheduler -> index in passes + 1
std::unordered_map<u32, u32> submissions;             ///< sceGnm call serial -> event id
u32 next_id = 1;
u32 generation = 1;
Clock::time_point start_time;
std::string trigger = "unknown";
std::atomic<u32> armed_flips{0};

std::atomic<u32> call_serial{0};
thread_local Call guest_call = Call::Unknown;
thread_local u32 guest_serial = 0;
thread_local u16 guest_index = 0;

thread_local const char* scopes[8];
thread_local u32 scope_depth = 0;
thread_local bool gpu_thread = false;

// Bindings of the next draw or dispatch on this thread.
struct TextureBinding {
    VAddr address;
    u32 format, width, height, levels, layers;
    bool storage;
};
struct BufferBinding {
    char kind;
    VAddr address;
    u64 size;
    u32 stride;
    bool written;
};
thread_local std::vector<TextureBinding> textures;
thread_local std::vector<BufferBinding> buffers;
thread_local Pending pending_targets;
struct PendingTransition {
    VAddr address;
    u32 format, old_layout, new_layout;
};
thread_local std::vector<PendingTransition> transitions;

std::atomic<double> stats_fps{0}, stats_worst{0}, stats_draws{0};

std::string Hex(u64 value) {
    return fmt::format("\"{:#x}\"", value);
}

std::string Escape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 2);
    out += '"';
    for (const char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (u < 0x20 || u >= 0x7f) {
            out += fmt::format("\\u{:04x}", u);
        } else {
            out += c;
        }
    }
    out += '"';
    return out;
}

const char* FormatName(u32 format) {
    static thread_local std::string name;
    name = vk::to_string(vk::Format(format));
    return name.c_str();
}

u32 BytesPerPixel(u32 format) {
    const auto f = vk::Format(format);
    if (f == vk::Format::eUndefined) {
        return 0;
    }
    return vk::blockSize(f);
}

/// Appends an event (mutex held). Returns it, or null when recording stopped meanwhile.
Event* Add(Kind kind, u32 parent = 0) {
    if (state.load(std::memory_order_relaxed) != Recording) {
        return nullptr;
    }
    Event& e = events.emplace_back();
    e.id = next_id++;
    e.kind = kind;
    e.cause = kind == Kind::Packet || kind == Kind::Submission || kind == Kind::CmdBuf ? 0 : cause;
    e.parent = parent;
    e.t_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start_time).count();
    if (gpu_thread) {
        e.thread = "gpu";
    } else if (DrawPipe::OnStageB()) {
        e.thread = "draw";
    } else {
        e.thread = Common::GetCurrentThreadName();
        if (e.thread.empty()) {
            e.thread = "other";
        }
    }
    for (u32 i = 0; i < scope_depth && i < std::size(scopes); ++i) {
        if (!e.context.empty()) {
            e.context += " > ";
        }
        e.context += scopes[i];
    }
    return &e;
}

std::string Bindings() {
    std::string out;
    if (!textures.empty()) {
        out += ",\"textures\":[";
        for (size_t i = 0; i < textures.size(); ++i) {
            const auto& t = textures[i];
            out += fmt::format("{}{{\"addr\":{},\"format\":\"{}\",\"size\":[{},{}],\"levels\":{},"
                               "\"layers\":{}{}}}",
                               i ? "," : "", Hex(t.address), FormatName(t.format), t.width,
                               t.height, t.levels, t.layers, t.storage ? ",\"storage\":true" : "");
        }
        out += ']';
    }
    if (!buffers.empty()) {
        out += ",\"buffers\":[";
        for (size_t i = 0; i < buffers.size(); ++i) {
            const auto& b = buffers[i];
            const char* kind = b.kind == 'v'   ? "vertex"
                               : b.kind == 'i' ? "index"
                               : b.kind == 'c' ? "constants (ring copy)"
                               : b.kind == 'u' ? "user data"
                                               : "buffer";
            out += fmt::format("{}{{\"kind\":\"{}\",\"addr\":{},\"size\":{}{}{}}}", i ? "," : "",
                               kind, Hex(b.address), b.size,
                               b.stride ? fmt::format(",\"stride\":{}", b.stride) : "",
                               b.written ? ",\"written\":true" : "");
        }
        out += ']';
    }
    textures.clear();
    buffers.clear();
    return out;
}

u32 OpenPass(const Scheduler& scheduler) {
    const auto it = open_pass.find(&scheduler);
    return it == open_pass.end() ? 0 : it->second;
}

// ---- Packet decoding (writer thread) ----

const char* OpcodeName(u32 op) {
    using Op = AmdGpu::PM4ItOpcode;
    switch (Op(op)) {
#define OPCODE(name)                                                                               \
    case Op::name:                                                                                 \
        return #name;
        OPCODE(Nop)
        OPCODE(SetBase)
        OPCODE(ClearState)
        OPCODE(IndexBufferSize)
        OPCODE(DispatchDirect)
        OPCODE(DispatchIndirect)
        OPCODE(AtomicGds)
        OPCODE(Atomic)
        OPCODE(OcclusionQuery)
        OPCODE(SetPredication)
        OPCODE(RegRmw)
        OPCODE(CondExec)
        OPCODE(PredExec)
        OPCODE(DrawIndirect)
        OPCODE(DrawIndexIndirect)
        OPCODE(IndexBase)
        OPCODE(DrawIndex2)
        OPCODE(ContextControl)
        OPCODE(IndexType)
        OPCODE(DrawIndirectMulti)
        OPCODE(DrawIndexAuto)
        OPCODE(NumInstances)
        OPCODE(DrawIndexMultiAuto)
        OPCODE(IndirectBufferConst)
        OPCODE(StrmoutBufferUpdate)
        OPCODE(DrawIndexOffset2)
        OPCODE(WriteData)
        OPCODE(DrawIndexIndirectMulti)
        OPCODE(MemSemaphore)
        OPCODE(WaitRegMem)
        OPCODE(IndirectBuffer)
        OPCODE(CopyData)
        OPCODE(CommandProcessorDma)
        OPCODE(PfpSyncMe)
        OPCODE(SurfaceSync)
        OPCODE(CondWrite)
        OPCODE(EventWrite)
        OPCODE(EventWriteEop)
        OPCODE(EventWriteEos)
        OPCODE(ReleaseMem)
        OPCODE(PreambleCntl)
        OPCODE(DmaData)
        OPCODE(ContextRegRmw)
        OPCODE(AcquireMem)
        OPCODE(Rewind)
        OPCODE(LoadShReg)
        OPCODE(LoadConfigReg)
        OPCODE(LoadContextReg)
        OPCODE(SetConfigReg)
        OPCODE(SetContextReg)
        OPCODE(SetContextRegIndirect)
        OPCODE(SetShReg)
        OPCODE(SetShRegOffset)
        OPCODE(SetQueueReg)
        OPCODE(SetUconfigReg)
        OPCODE(LoadConstRam)
        OPCODE(WriteConstRam)
        OPCODE(DumpConstRam)
        OPCODE(IncrementCeCounter)
        OPCODE(IncrementDeCounter)
        OPCODE(WaitOnCeCounter)
        OPCODE(WaitOnDeCounterDiff)
        OPCODE(GetLodStats)
        OPCODE(DrawIndexIndirectCountMulti)
#undef OPCODE
    }
    return nullptr;
}

bool IsDraw(u32 op) {
    using Op = AmdGpu::PM4ItOpcode;
    switch (Op(op)) {
    case Op::DrawIndex2:
    case Op::DrawIndexOffset2:
    case Op::DrawIndexAuto:
    case Op::DrawIndirect:
    case Op::DrawIndirectMulti:
    case Op::DrawIndexIndirect:
    case Op::DrawIndexIndirectMulti:
    case Op::DrawIndexIndirectCountMulti:
        return true;
    default:
        return false;
    }
}

bool IsDispatch(u32 op) {
    using Op = AmdGpu::PM4ItOpcode;
    return Op(op) == Op::DispatchDirect || Op(op) == Op::DispatchIndirect;
}

/// Register names: the fields of AmdGpu::Regs (regs*.h) by word offset.
struct RegName {
    u32 word, count;
    std::string name;
};

const std::vector<RegName>& RegisterNames() {
    static const std::vector<RegName> table = [] {
        std::vector<RegName> t;
        auto regs = std::make_unique<AmdGpu::Regs>();
        const auto* base = reinterpret_cast<const u8*>(regs->reg_array.data());
        const auto add = [&](const char* name, const auto& field) {
            const u32 word = u32((reinterpret_cast<const u8*>(&field) - base) / 4);
            t.push_back({word, u32((sizeof(field) + 3) / 4), name});
        };
        const auto add_array = [&](const char* name, const auto& array) {
            for (size_t i = 0; i < std::size(array); ++i) {
                const u32 word = u32((reinterpret_cast<const u8*>(&array[i]) - base) / 4);
                t.push_back(
                    {word, u32((sizeof(array[i]) + 3) / 4), fmt::format("{}[{}]", name, i)});
            }
        };
        const auto add_program = [&](const char* name, const auto& program) {
            const u32 word = u32((reinterpret_cast<const u8*>(&program) - base) / 4);
            const u32 ud = u32((reinterpret_cast<const u8*>(&program.user_data) -
                                reinterpret_cast<const u8*>(&program)) / 4);
            t.push_back({word, ud, name});
            for (size_t i = 0; i < program.user_data.size(); ++i) {
                t.push_back({word + ud + u32(i), 1, fmt::format("{}.user_data[{}]", name, i)});
            }
        };
        auto& r = *regs;
        add_program("ps_program", r.ps_program);
        add_program("vs_program", r.vs_program);
        add_program("gs_program", r.gs_program);
        add_program("es_program", r.es_program);
        add_program("hs_program", r.hs_program);
        add_program("ls_program", r.ls_program);
        add_program("cs_program", r.cs_program);
#define REG(field) add(#field, r.field)
#define REGS(field) add_array(#field, r.field)
        REG(depth_render_control);
        REG(depth_view);
        REG(depth_render_override);
        REG(depth_htile_data_base);
        REG(depth_bounds_min);
        REG(depth_bounds_max);
        REG(stencil_clear);
        REG(depth_clear);
        REG(screen_scissor);
        REG(ta_bc_base);
        REG(window_offset);
        REG(window_scissor);
        REG(color_target_mask);
        REG(color_shader_mask);
        REG(generic_scissor);
        REGS(viewport_scissors);
        REGS(viewport_depths);
        REG(index_offset);
        REG(primitive_restart_index);
        REG(blend_constants);
        REG(stencil_control);
        REG(stencil_ref_front);
        REG(stencil_ref_back);
        REGS(viewports);
        REGS(clip_user_data);
        REGS(ps_inputs);
        REG(vs_output_config);
        REG(ps_input_ena);
        REG(ps_input_addr);
        REG(barycentric_control);
        REG(shader_pos_format);
        REG(z_export_format);
        REG(color_export_format);
        REGS(blend_control);
        REG(index_base_address);
        REG(draw_initiator);
        REG(depth_control);
        REG(color_control);
        REG(depth_shader_control);
        REG(clipper_control);
        REG(polygon_control);
        REG(viewport_control);
        REG(vs_output_control);
        REG(line_control);
        REG(hs_clamp);
        REG(vgt_gs_mode);
        REG(vgt_gs_onchip_control);
        REG(mode_control);
        REG(vgt_gsvs_ring_offset_1);
        REG(vgt_gsvs_ring_offset_2);
        REG(vgt_gsvs_ring_offset_3);
        REG(vgt_gs_out_prim_type);
        REG(index_size);
        REG(max_index_size);
        REG(index_buffer_type);
        REG(enable_primitive_id);
        REG(enable_primitive_restart);
        REG(vgt_instance_step_rate_0);
        REG(vgt_instance_step_rate_1);
        REG(vgt_esgs_ring_itemsize);
        REG(vgt_gsvs_ring_itemsize);
        REG(stage_enable);
        REG(ls_hs_config);
        REG(vgt_gs_vert_itemsize);
        REG(tess_config);
        REG(poly_offset);
        REG(vgt_gs_instance_cnt);
        REG(vgt_strmout_config);
        REG(vgt_strmout_buffer_config);
        REG(aa_config);
        REG(cp_strmout_cntl);
        REG(vgt_esgs_ring_size);
        REG(vgt_gsvs_ring_size);
        REG(primitive_type);
        REG(num_indices);
        REG(num_instances);
        REG(vgt_tf_memory_base);
#undef REG
#undef REGS
        // Color and depth buffers by member (the fields regs_color.h / regs_depth.h name).
        for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS; ++i) {
            const auto& cb = r.color_buffers[i];
            const auto member = [&](const char* name, const auto& field) {
                t.push_back({u32((reinterpret_cast<const u8*>(&field) - base) / 4),
                             u32((sizeof(field) + 3) / 4),
                             fmt::format("color_buffers[{}].{}", i, name)});
            };
            member("base_address", cb.base_address);
            member("pitch", cb.pitch);
            member("slice", cb.slice);
            member("view", cb.view);
            member("info", cb.info);
            member("attrib", cb.attrib);
            member("cmask_base_address", cb.cmask_base_address);
            member("cmask_slice", cb.cmask_slice);
            member("fmask_base_address", cb.fmask_base_address);
            member("fmask_slice", cb.fmask_slice);
            member("clear_word0", cb.clear_word0);
            member("clear_word1", cb.clear_word1);
        }
        {
            const auto& db = r.depth_buffer;
            const auto member = [&](const char* name, const auto& field) {
                t.push_back({u32((reinterpret_cast<const u8*>(&field) - base) / 4),
                             u32((sizeof(field) + 3) / 4), fmt::format("depth_buffer.{}", name)});
            };
            member("z_info", db.z_info);
            member("stencil_info", db.stencil_info);
            member("z_read_base", db.z_read_base);
            member("stencil_read_base", db.stencil_read_base);
            member("z_write_base", db.z_write_base);
            member("stencil_write_base", db.stencil_write_base);
            member("depth_size", db.depth_size);
            member("depth_slice", db.depth_slice);
        }
        // Narrowest match first: members before the structures holding them.
        std::ranges::sort(t, [](const RegName& a, const RegName& b) {
            return a.word != b.word ? a.word < b.word : a.count < b.count;
        });
        return t;
    }();
    return table;
}

/// The name of register word `word` (absolute), "+n" inside a multi-word field.
std::string RegisterName(u32 word) {
    const auto& table = RegisterNames();
    const RegName* best = nullptr;
    // Fields do not overlap except members inside a structure: the narrowest wins.
    auto it = std::ranges::upper_bound(table, word, {}, &RegName::word);
    while (it != table.begin()) {
        --it;
        if (word < it->word + it->count && (!best || it->count < best->count)) {
            best = &*it;
        }
        if (word - it->word > 64) {
            break;
        }
    }
    if (!best) {
        return {};
    }
    if (best->count > 1 && word != best->word) {
        return fmt::format("{}+{}", best->name, word - best->word);
    }
    return best->name;
}

struct Decoded {
    std::string json; ///< members of "decoded"
    std::string text; ///< one line
};

Decoded DecodePacket(const Event& e) {
    using namespace AmdGpu;
    Decoded d;
    const u32* w = e.words.data();
    const u32 n = static_cast<u32>(e.words.size());
    const auto word = [&](u32 i) -> u32 { return i < n ? w[i] : 0; };
    const u32 op = (word(0) >> 8) & 0xff;
    const auto add = [&](std::string_view key, const std::string& value) {
        d.json += fmt::format("{}\"{}\":{}", d.json.empty() ? "" : ",", key, value);
    };
    const auto num = [&](std::string_view key, u64 value) { add(key, fmt::format("{}", value)); };
    const auto hex = [&](std::string_view key, u64 value) { add(key, Hex(value)); };
    const auto str = [&](std::string_view key, std::string_view value) { add(key, Escape(value)); };
    switch (PM4ItOpcode(op)) {
    case PM4ItOpcode::SetConfigReg:
    case PM4ItOpcode::SetContextReg:
    case PM4ItOpcode::SetShReg:
    case PM4ItOpcode::SetUconfigReg: {
        const u32 base = op == u32(PM4ItOpcode::SetConfigReg)    ? Regs::ConfigRegWordOffset
                         : op == u32(PM4ItOpcode::SetContextReg) ? Regs::ContextRegWordOffset
                         : op == u32(PM4ItOpcode::SetShReg)      ? Regs::ShRegWordOffset
                                                                 : Regs::UconfigRegWordOffset;
        const u32 offset = word(1) & 0xffff;
        hex("base", base);
        hex("reg_offset", offset);
        std::string regs = "[";
        std::string first;
        const u32 values = e.num_words > 2 ? e.num_words - 2 : 0;
        for (u32 i = 0; i < values && 2 + i < n; ++i) {
            const u32 reg = base + offset + i;
            std::string name = RegisterName(reg);
            // SetShReg's compute range goes to the queue's ComputeProgram (liverpool.cpp).
            if (op == u32(PM4ItOpcode::SetShReg) && offset + i >= 0x200 &&
                offset + i < 0x200 + sizeof(ComputeProgram) / 4 && name.empty()) {
                name = fmt::format("cs_program+{}", offset + i - 0x200);
            }
            if (i == 0) {
                first = name;
            }
            regs += fmt::format("{}{{\"reg\":{},\"name\":{},\"value\":{}}}", i ? "," : "",
                                Hex(reg), name.empty() ? "null" : Escape(name), Hex(word(2 + i)));
        }
        regs += ']';
        add("registers", regs);
        d.text = fmt::format("{} register{} from {:#x}{}", values, values == 1 ? "" : "s",
                             base + offset, first.empty() ? "" : fmt::format(" ({})", first));
        break;
    }
    case PM4ItOpcode::Nop: {
        const u32 payload = word(1);
        const char* what = nullptr;
        switch (payload) {
        case PM4CmdNop::PayloadType::DebugMarkerPush:
            what = "debug marker push";
            break;
        case PM4CmdNop::PayloadType::DebugMarkerPop:
            what = "debug marker pop";
            break;
        case PM4CmdNop::PayloadType::DebugSetMarker:
            what = "debug marker";
            break;
        case PM4CmdNop::PayloadType::DebugColorMarkerPush:
            what = "debug colour marker push";
            break;
        case PM4CmdNop::PayloadType::SetVsharpInUdata:
            what = "hint: V# in user data next";
            break;
        case PM4CmdNop::PayloadType::SetTsharpInUdata:
            what = "hint: T# in user data next";
            break;
        case PM4CmdNop::PayloadType::SetSsharpInUdata:
            what = "hint: S# in user data next";
            break;
        case PM4CmdNop::PayloadType::PatchedFlip:
            what = "flip (patched flip request: the frame ends here)";
            break;
        case PM4CmdNop::PayloadType::PrepareFlip:
        case PM4CmdNop::PayloadType::PrepareFlipLabel:
        case PM4CmdNop::PayloadType::PrepareFlipInterrupt:
        case PM4CmdNop::PayloadType::PrepareFlipInterruptLabel:
            what = "flip request (unpatched)";
            break;
        default:
            break;
        }
        if (what) {
            str("payload", what);
            d.text = what;
            if (payload == PM4CmdNop::PayloadType::DebugMarkerPush ||
                payload == PM4CmdNop::PayloadType::DebugColorMarkerPush ||
                payload == PM4CmdNop::PayloadType::DebugSetMarker) {
                const u32 bytes = (e.num_words - 2) * 4;
                std::string label(reinterpret_cast<const char*>(w + 2),
                                  std::min<size_t>(bytes, (n > 2 ? n - 2 : 0) * 4));
                label = label.substr(0, label.find('\0'));
                str("label", label);
                d.text += ": " + label;
            }
        } else {
            d.text = e.num_words > 1
                         ? fmt::format("no operation, {} words of data (first {:#010x})",
                                       e.num_words - 1, payload)
                         : "no operation";
            if (e.num_words == 2 && n > 1) {
                hex("data", payload);
            }
        }
        break;
    }
    case PM4ItOpcode::DrawIndex2: {
        num("max_size", word(1));
        hex("index_base", word(2) | u64(word(3)) << 32);
        num("index_count", word(4));
        hex("draw_initiator", word(5));
        d.text = fmt::format("indexed draw, {} indices from {:#x}", word(4),
                             word(2) | u64(word(3)) << 32);
        break;
    }
    case PM4ItOpcode::DrawIndexOffset2: {
        num("max_size", word(1));
        num("index_offset", word(2));
        num("index_count", word(3));
        hex("draw_initiator", word(4));
        d.text = fmt::format("indexed draw, {} indices from index {}", word(3), word(2));
        break;
    }
    case PM4ItOpcode::DrawIndexAuto: {
        num("vertex_count", word(1));
        hex("draw_initiator", word(2));
        d.text = fmt::format("draw, {} vertices (auto index)", word(1));
        break;
    }
    case PM4ItOpcode::DrawIndirect:
    case PM4ItOpcode::DrawIndexIndirect: {
        num("data_offset", word(1));
        d.text = fmt::format("{}indirect draw, arguments at +{:#x} of the SetBase table",
                             op == u32(PM4ItOpcode::DrawIndexIndirect) ? "indexed " : "", word(1));
        break;
    }
    case PM4ItOpcode::DrawIndirectMulti:
    case PM4ItOpcode::DrawIndexIndirectMulti: {
        num("data_offset", word(1));
        num("count", word(4));
        num("stride", word(5));
        d.text = fmt::format("{}multi indirect draw, {} x {} bytes at +{:#x}",
                             op == u32(PM4ItOpcode::DrawIndexIndirectMulti) ? "indexed " : "",
                             word(4), word(5), word(1));
        break;
    }
    case PM4ItOpcode::DrawIndexIndirectCountMulti: {
        num("data_offset", word(1));
        num("count", word(5));
        hex("count_addr", word(6) | u64(word(7)) << 32);
        num("stride", word(8));
        d.text = fmt::format("indexed multi indirect draw, up to {} (count {})", word(5),
                             (word(4) >> 30) & 1 ? "from memory" : "in packet");
        break;
    }
    case PM4ItOpcode::DispatchDirect: {
        num("dim_x", word(1));
        num("dim_y", word(2));
        num("dim_z", word(3));
        hex("dispatch_initiator", word(4));
        d.text = fmt::format("dispatch {}x{}x{} groups{}", word(1), word(2), word(3),
                             (word(4) & 1) ? "" : " (not initiated: skipped)");
        break;
    }
    case PM4ItOpcode::DispatchIndirect: {
        num("data_offset", word(1));
        d.text = e.queue > 0 ? fmt::format("indirect dispatch, arguments at {:#x}",
                                           word(1) | u64(word(2) & 0xffff) << 32)
                             : fmt::format("indirect dispatch, arguments at +{:#x}", word(1));
        break;
    }
    case PM4ItOpcode::IndexType:
        num("index_type", word(1) & 3);
        d.text = (word(1) & 3) == 0 ? "16-bit indices" : "32-bit indices";
        break;
    case PM4ItOpcode::NumInstances:
        num("num_instances", word(1));
        d.text = fmt::format("{} instances", word(1));
        break;
    case PM4ItOpcode::IndexBase:
        hex("address", word(1) | u64(word(2)) << 32);
        d.text = fmt::format("index buffer at {:#x}", word(1) | u64(word(2)) << 32);
        break;
    case PM4ItOpcode::IndexBufferSize:
        num("num_indices", word(1));
        d.text = fmt::format("index buffer of {} indices", word(1));
        break;
    case PM4ItOpcode::SetBase: {
        const u64 address = word(2) | u64(word(3) & 0xffff) << 32;
        num("base_index", word(1) & 0xf);
        hex("address", address);
        d.text = fmt::format("base {} = {:#x} (indirect arguments)", word(1) & 0xf, address);
        break;
    }
    case PM4ItOpcode::IndirectBuffer:
    case PM4ItOpcode::IndirectBufferConst: {
        const u64 address = word(1) | u64(word(2) & 0xffff) << 32;
        hex("address", address);
        num("size_dw", word(3) & 0xfffff);
        d.text = fmt::format("call {} buffer at {:#x}, {} words",
                             op == u32(PM4ItOpcode::IndirectBufferConst) ? "constant" : "indirect",
                             address, word(3) & 0xfffff);
        break;
    }
    case PM4ItOpcode::EventWrite: {
        const auto type = EventType(word(1) & 0x3f);
        const auto index = EventIndex((word(1) >> 8) & 0xf);
        const auto type_name = magic_enum::enum_name(type);
        str("event_type",
            type_name.empty() ? fmt::format("{}", u32(type)) : std::string(type_name));
        str("event_index", std::string(magic_enum::enum_name(index)));
        if (n >= 4) {
            hex("address", word(2) | u64(word(3)) << 32);
        }
        d.text = fmt::format("event {}", type_name.empty() ? fmt::format("{}", u32(type))
                                                           : std::string(type_name));
        break;
    }
    case PM4ItOpcode::EventWriteEop:
    case PM4ItOpcode::EventWriteEos:
    case PM4ItOpcode::ReleaseMem: {
        const auto type = EventType(word(1) & 0x3f);
        const auto type_name = magic_enum::enum_name(type);
        str("event_type",
            type_name.empty() ? fmt::format("{}", u32(type)) : std::string(type_name));
        u64 address = 0;
        std::string what;
        if (op == u32(PM4ItOpcode::EventWriteEop)) {
            address = word(2) | u64(word(3) & 0xffff) << 32;
            const u32 data_sel = word(3) >> 29, int_sel = (word(3) >> 24) & 3;
            num("data_sel", data_sel);
            num("int_sel", int_sel);
            hex("data", word(4) | u64(word(5)) << 32);
            what = fmt::format("end of pipe: {}{}", data_sel ? "write fence" : "no write",
                               int_sel ? " + interrupt" : "");
        } else if (op == u32(PM4ItOpcode::EventWriteEos)) {
            address = word(2) | u64(word(3) & 0xffff) << 32;
            const u32 command = word(3) >> 29;
            num("command", command);
            hex("data", word(4));
            what = command == 1 ? "end of shader: GDS store" : "end of shader: write fence";
        } else {
            address = word(3) | u64(word(4)) << 32;
            num("data_sel", word(2) >> 29);
            hex("data", word(5) | u64(word(6)) << 32);
            what = "release memory (compute end of pipe)";
        }
        hex("address", address);
        d.text = fmt::format("{} at {:#x}", what, address);
        break;
    }
    case PM4ItOpcode::WaitRegMem: {
        static constexpr const char* functions[] = {"always", "<",  "<=", "==",
                                                    "!=",     ">=", ">",  "?"};
        const u32 fn = word(1) & 7;
        const bool memory = (word(1) >> 4) & 1;
        const u64 address = u64(word(2) & ~3u) | u64(word(3)) << 32;
        str("function", functions[fn]);
        str("space", memory ? "memory" : "register");
        if (memory) {
            hex("address", address);
        } else {
            hex("reg", word(2) & 0xffff);
        }
        hex("reference", word(4));
        hex("mask", word(5));
        d.text = memory ? fmt::format("wait until [{:#x}] & {:#x} {} {:#x}", address, word(5),
                                      functions[fn], word(4))
                        : fmt::format("wait until reg {:#x} & {:#x} {} {:#x}", word(2) & 0xffff,
                                      word(5), functions[fn], word(4));
        break;
    }
    case PM4ItOpcode::WriteData: {
        const u64 address = word(2) | u64(word(3)) << 32;
        const u32 count = e.num_words > 4 ? e.num_words - 4 : 0;
        num("dst_sel", (word(1) >> 8) & 0xf);
        hex("address", address);
        num("dwords", count);
        d.text = fmt::format("write {} dword{} to {:#x}{}", count, count == 1 ? "" : "s", address,
                             count == 1 && n > 4 ? fmt::format(" = {:#x}", word(4)) : "");
        break;
    }
    case PM4ItOpcode::DmaData: {
        const u32 control = word(1);
        const u32 dst_sel = (control >> 20) & 3, src_sel = (control >> 29) & 3;
        static constexpr const char* src_names[] = {"memory", "GDS", "data", "memory (L2)"};
        static constexpr const char* dst_names[] = {"memory", "GDS", "?", "memory (L2)"};
        const u64 src = word(2) | u64(word(3)) << 32, dst = word(4) | u64(word(5)) << 32;
        const u32 bytes = word(6) & 0x1fffff;
        str("src_sel", src_names[src_sel]);
        str("dst_sel", dst_names[dst_sel]);
        if (src_sel == 2) {
            hex("data", word(2));
        } else {
            hex("src", src_sel == 1 ? word(2) : src);
        }
        hex("dst", dst_sel == 1 ? word(4) : dst);
        num("bytes", bytes);
        d.text = src_sel == 2 ? fmt::format("DMA fill {} bytes at {:#x} with {:#x}", bytes, dst,
                                            word(2))
                              : fmt::format("DMA {} bytes {} {:#x} -> {} {:#x}", bytes,
                                            src_names[src_sel], src, dst_names[dst_sel], dst);
        if (word(4) == 0x3022C) {
            d.text += " (ignored by the renderer)";
        }
        break;
    }
    case PM4ItOpcode::AcquireMem: {
        hex("cp_coher_cntl", word(1));
        hex("size", (word(2) | u64(word(3) & 0xff) << 32) << 8);
        hex("base", (word(4) | u64(word(5) & 0xffffff) << 32) << 8);
        d.text = "acquire memory (cache invalidate/flush; no Vulkan work)";
        break;
    }
    case PM4ItOpcode::WriteConstRam:
        num("offset", word(1) & 0xffff);
        num("bytes", (e.num_words - 2) * 4);
        d.text = fmt::format("constant RAM +{:#x}: {} bytes", word(1) & 0xffff,
                             (e.num_words - 2) * 4);
        break;
    case PM4ItOpcode::DumpConstRam: {
        const u64 address = word(3) | u64(word(4)) << 32;
        num("offset", word(1) & 0xffff);
        num("bytes", (word(2) & 0x7fff) * 4);
        hex("address", address);
        d.text = fmt::format("constant RAM +{:#x} -> {:#x}, {} bytes", word(1) & 0xffff, address,
                             (word(2) & 0x7fff) * 4);
        break;
    }
    case PM4ItOpcode::IncrementCeCounter:
        d.text = "constant engine counter += 1";
        break;
    case PM4ItOpcode::IncrementDeCounter:
        d.text = "draw engine counter += 1";
        break;
    case PM4ItOpcode::WaitOnCeCounter:
        d.text = "draw engine waits for the constant engine";
        break;
    case PM4ItOpcode::WaitOnDeCounterDiff:
        num("diff", word(1));
        d.text = fmt::format("constant engine waits until at most {} ahead", word(1));
        break;
    case PM4ItOpcode::ContextControl:
        hex("load_control", word(1));
        hex("shadow_enable", word(2));
        d.text = "context control";
        break;
    case PM4ItOpcode::ClearState:
        d.text = "all context registers to their defaults";
        break;
    case PM4ItOpcode::PfpSyncMe:
        d.text = "prefetch parser waits for the micro engine";
        break;
    case PM4ItOpcode::MemSemaphore: {
        const u64 address = (u64(word(1)) & ~7ull) | u64(word(2) & 0xff) << 32;
        const bool signal = ((word(2) >> 29) & 7) == 6;
        hex("address", address);
        str("operation", signal ? "signal" : "wait");
        d.text = fmt::format("semaphore {} at {:#x}", signal ? "signal" : "wait", address);
        break;
    }
    case PM4ItOpcode::Rewind:
        d.text = "rewind (wait until the following packets are valid)";
        break;
    case PM4ItOpcode::CondExec:
        num("exec_count", word(3) & 0x3fff);
        d.text = fmt::format("skip {} words if [{:#x}] is zero", word(3) & 0x3fff,
                             (u64(word(1)) & ~3ull) | u64(word(2) & 0xffff) << 32);
        break;
    case PM4ItOpcode::SetQueueReg:
        hex("reg_offset", word(1) & 0xff);
        d.text = "set queue register (not implemented: ignored)";
        break;
    default:
        d.text = OpcodeName(op) ? "" : fmt::format("unknown opcode {:#x}", op);
        break;
    }
    return d;
}

std::string ReadSetting(const char* key) {
    const char* path = std::getenv("BB_CONFIG");
    if (!path) {
        return {};
    }
    FILE* f = std::fopen(path, "r");
    if (!f) {
        return {};
    }
    std::string value;
    char line[512];
    const size_t key_len = std::strlen(key);
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, key, key_len) == 0 && line[key_len] == '=') {
            value = line + key_len + 1;
            while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) {
                value.pop_back();
            }
        }
    }
    std::fclose(f);
    return value;
}

std::string Summary(const std::vector<std::vector<u32>>& produced) {
    std::map<std::string, u32> packets_by_opcode;
    std::map<std::string, std::pair<u32, u32>> cross; ///< draw/dispatch opcode: packets, events
    std::map<std::string, u32> packet_mismatch;        ///< opcode: packets with != 1 event
    std::map<std::string, u32> ends, dropped, submits, copies_n, unattributed, end_by_opcode;
    std::map<std::string, u64> copies_bytes;
    u32 packets = 0, submissions = 0, cmdbufs = 0, draws = 0, dispatches = 0, barriers = 0,
        transitions_n = 0, submits_n = 0, waits = 0, commands = 0, presents = 0;
    u64 wait_ns = 0, copied = 0;
    std::map<u32, const Event*> by_id;
    for (const auto& e : events) {
        by_id[e.id] = &e;
    }
    const auto opcode_of = [&](u32 id) -> std::string {
        const auto it = by_id.find(id);
        if (it == by_id.end()) {
            return "(no cause)";
        }
        if (it->second->kind == Kind::Command) {
            return "(queued GPU command)";
        }
        if (it->second->kind != Kind::Packet) {
            return KindName(it->second->kind);
        }
        const u32 op = (it->second->words.empty() ? 0 : it->second->words[0] >> 8) & 0xff;
        const char* name = OpcodeName(op);
        return name ? name : fmt::format("{:#x}", op);
    };
    for (const auto& e : events) {
        switch (e.kind) {
        case Kind::Packet: {
            ++packets;
            const u32 op = (e.words.empty() ? 0 : e.words[0] >> 8) & 0xff;
            const char* name = OpcodeName(op);
            ++packets_by_opcode[name ? name : fmt::format("{:#x}", op)];
            if (IsDraw(op) || IsDispatch(op)) {
                auto& c = cross[name];
                ++c.first;
                u32 n = 0;
                for (const u32 id : produced[e.id]) {
                    const Kind k = by_id[id]->kind;
                    n += k == Kind::Draw || k == Kind::Dropped || k == Kind::Dispatch;
                }
                c.second += n;
                // A dispatch the initiator bit disables records nothing, by design.
                if (n != 1 && !(IsDispatch(op) && n == 0)) {
                    ++packet_mismatch[name];
                }
            }
            break;
        }
        case Kind::Submission:
            ++submissions;
            break;
        case Kind::CmdBuf:
            ++cmdbufs;
            break;
        case Kind::Command:
            ++commands;
            break;
        case Kind::Draw:
            ++draws;
            break;
        case Kind::Dropped:
            ++dropped[e.label ? e.label : "?"];
            break;
        case Kind::Dispatch:
            ++dispatches;
            break;
        case Kind::PassEnd: {
            const std::string reason = std::string(e.label ? e.label : "unattributed") +
                                       (e.context.empty() ? "" : " [" + e.context + "]");
            ++ends[reason];
            ++end_by_opcode[std::string(e.label ? e.label : "unattributed") + " <- " +
                            opcode_of(e.cause)];
            break;
        }
        case Kind::Copy: {
            const std::string op = std::string(e.label ? e.label : "?") +
                                   (e.context.empty() ? "" : " [" + e.context + "]");
            ++copies_n[op];
            copies_bytes[op] += e.bytes;
            copied += e.bytes;
            break;
        }
        case Kind::Barrier:
            ++barriers;
            transitions_n += u32(e.value);
            break;
        case Kind::Submit:
            ++submits_n;
            ++submits[e.context.empty() ? "unattributed" : e.context];
            break;
        case Kind::GpuWait:
            ++waits;
            wait_ns += e.value;
            break;
        case Kind::Present:
            ++presents;
            break;
        default:
            break;
        }
        if (e.kind != Kind::Packet && e.kind != Kind::Submission && e.kind != Kind::CmdBuf &&
            e.kind != Kind::Command && e.cause == 0) {
            ++unattributed[KindName(e.kind)];
        }
    }
    // Passes: attachment traffic. A pass loads an attachment it does not clear (or discard) and
    // stores what it keeps; on a tile-based GPU each is a full read or write of the area.
    u32 load_ops[3][3]{}, store_ops[3][3]{}; // [color/depth/stencil][load, clear, dont care]
    double mp_loaded = 0, mp_stored = 0, bytes_loaded = 0, bytes_stored = 0;
    u32 same_targets = 0, empty_passes = 0, unknown_bpp = 0;
    std::map<std::string, u32> by_scheduler;
    struct Big {
        double mp;
        u32 begin;
    };
    std::vector<Big> big;
    for (const auto& p : passes) {
        ++by_scheduler[p.scheduler];
        same_targets += p.same_targets;
        empty_passes += p.draws == 0;
        const double area = double(p.width) * p.height * std::max(p.layers, 1u) / 1e6;
        double pass_mp = 0;
        u64 last_depth_view = 0;
        bool depth_loaded = false, depth_stored = false;
        for (const auto& a : p.attachments) {
            const u32 role = a.role[0] == 'c' ? 0 : a.role[0] == 'd' ? 1 : 2;
            const u32 load = a.load_op == u32(vk::AttachmentLoadOp::eLoad)    ? 0
                             : a.load_op == u32(vk::AttachmentLoadOp::eClear) ? 1
                                                                               : 2;
            const u32 store = a.store_op == u32(vk::AttachmentStoreOp::eStore) ? 0 : 2;
            ++load_ops[role][load];
            ++store_ops[role][store];
            const u32 bpp = a.bytes_per_pixel ? a.bytes_per_pixel : 4;
            unknown_bpp += a.bytes_per_pixel == 0;
            // Depth and stencil of one image: its pixels count once, the bytes per aspect.
            if (role != 0) {
                if (a.view != last_depth_view) {
                    depth_loaded = depth_stored = false;
                    last_depth_view = a.view;
                }
                if (load == 0) {
                    bytes_loaded += area * 1e6 * bpp * a.samples;
                    if (!depth_loaded) {
                        depth_loaded = true;
                        mp_loaded += area;
                        pass_mp += area;
                    }
                }
                if (store == 0) {
                    bytes_stored += area * 1e6 * bpp * a.samples;
                    if (!depth_stored) {
                        depth_stored = true;
                        mp_stored += area;
                        pass_mp += area;
                    }
                }
                continue;
            }
            if (load == 0) {
                mp_loaded += area;
                pass_mp += area;
                bytes_loaded += area * 1e6 * bpp * a.samples;
            }
            if (store == 0) {
                mp_stored += area;
                pass_mp += area;
                bytes_stored += area * 1e6 * bpp * a.samples;
            }
        }
        big.push_back({pass_mp, p.begin});
    }
    std::ranges::sort(big, [](const Big& a, const Big& b) { return a.mp > b.mp; });
    const auto map_json = [](const auto& m) {
        std::string out = "{";
        bool first = true;
        for (const auto& [k, v] : m) {
            out += fmt::format("{}{}:{}", first ? "" : ",", Escape(k), v);
            first = false;
        }
        return out + "}";
    };
    std::string cross_json = "{";
    bool first = true;
    for (const auto& [k, v] : cross) {
        cross_json += fmt::format("{}{}:{{\"packets\":{},\"renderer_events\":{},"
                                  "\"packets_not_one_event\":{}}}",
                                  first ? "" : ",", Escape(k), v.first, v.second,
                                  packet_mismatch.contains(k) ? packet_mismatch[k] : 0);
        first = false;
    }
    cross_json += "}";
    std::string ops_json;
    static constexpr const char* roles[] = {"color", "depth", "stencil"};
    for (u32 r = 0; r < 3; ++r) {
        ops_json += fmt::format("{}\"{}\":{{\"load\":{},\"clear\":{},\"dont_care\":{},"
                                "\"store\":{},\"store_dont_care\":{}}}",
                                r ? "," : "", roles[r], load_ops[r][0], load_ops[r][1],
                                load_ops[r][2], store_ops[r][0], store_ops[r][2]);
    }
    std::string big_json = "[";
    for (size_t i = 0; i < big.size() && i < 12; ++i) {
        big_json += fmt::format("{}{{\"pass\":{},\"mp_loaded_plus_stored\":{:.3f}}}", i ? "," : "",
                                big[i].begin, big[i].mp);
    }
    big_json += "]";
    std::string out;
    out += fmt::format("{{\"packets\":{},\"packets_by_opcode\":{},\"submissions\":{},"
                       "\"command_buffers\":{},\"queued_gpu_commands\":{},",
                       packets, map_json(packets_by_opcode), submissions, cmdbufs, commands);
    out += fmt::format("\"draws\":{},\"draws_dropped\":{},\"dispatches\":{},"
                       "\"cross_check\":{},",
                       draws, map_json(dropped), dispatches, cross_json);
    out += fmt::format("\"render_passes\":{},\"render_passes_by_scheduler\":{},"
                       "\"pass_ends_by_reason\":{},\"pass_ends_by_reason_and_cause\":{},"
                       "\"passes_with_same_targets_as_previous\":{},\"passes_without_draws\":{},"
                       "\"attachment_ops\":{{{}}},",
                       passes.size(), map_json(by_scheduler), map_json(ends),
                       map_json(end_by_opcode), same_targets, empty_passes, ops_json);
    out += fmt::format("\"attachment_megapixels_loaded\":{:.3f},"
                       "\"attachment_megapixels_stored\":{:.3f},"
                       "\"attachment_bytes_loaded_estimate\":{:.0f},"
                       "\"attachment_bytes_stored_estimate\":{:.0f},"
                       "\"attachments_with_unknown_format\":{},\"largest_passes\":{},",
                       mp_loaded, mp_stored, bytes_loaded, bytes_stored, unknown_bpp, big_json);
    out += fmt::format("\"barriers\":{},\"image_transitions\":{},\"copies_by_op\":{},"
                       "\"bytes_by_op\":{},\"bytes_copied\":{},",
                       barriers, transitions_n, map_json(copies_n), map_json(copies_bytes), copied);
    out += fmt::format("\"queue_submits\":{},\"submits_by_reason\":{},\"gpu_waits\":{},"
                       "\"gpu_wait_ms\":{:.3f},\"presents\":{},\"unattributed_events\":{},",
                       submits_n, map_json(submits), waits, wait_ns / 1e6, presents,
                       map_json(unattributed));
    const double fps = stats_fps.load();
    out += fmt::format("\"frame_stats\":{}",
                       fps > 0 ? fmt::format("{{\"fps\":{:.1f},\"worst_frame_ms\":{:.1f},"
                                             "\"draws_per_frame\":{:.0f}}}",
                                             fps, stats_worst.load(), stats_draws.load())
                               : std::string("null"));
    out += "}";
    return out;
}

void Write(std::string how) {
    std::scoped_lock lk{mutex};
    // Every packet: the renderer events it caused.
    std::vector<std::vector<u32>> produced(next_id);
    for (const auto& e : events) {
        if (e.cause && e.cause < next_id) {
            produced[e.cause].push_back(e.id);
        }
    }
    // Pass end events: their pass.
    std::string out;
    out.reserve(8 << 20);
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    char stamp[32], iso[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    std::strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S", &tm);
    const auto env = [](const char* name) -> std::string {
        const char* value = std::getenv(name);
        return value ? Escape(value) : "null";
    };
    out += "{\"format\":\"bbport-frame-capture\",\"version\":1,";
    out += fmt::format("\"captured_at\":\"{}\",\"trigger\":{},", iso, Escape(how));
    // The port has no revision compiled in: when this file was compiled, and BB_BUILD_ID if
    // the start script sets one.
    out += fmt::format("\"build\":{{\"compiled\":\"{} {}\",\"BB_BUILD_ID\":{}}},", __DATE__,
                       __TIME__, env("BB_BUILD_ID"));
    out += fmt::format("\"settings\":{{\"BB_RENDER_RES\":{},\"BB_OUTPUT_RES\":{},"
                       "\"output_res\":{},\"upscaler\":{},\"preset\":{},\"live_resolution\":{},"
                       "\"frame_cap\":{},\"fps_mode\":{}}},",
                       env("BB_RENDER_RES"), env("BB_OUTPUT_RES"),
                       Escape(ReadSetting("output_res")),
                       Escape(ReadSetting("upscaler")), Escape(ReadSetting("preset")),
                       Escape(ReadSetting("live_resolution")), Escape(ReadSetting("frame_cap")),
                       Escape(ReadSetting("fps_mode")));
    out += "\"frame_boundary\":\"from the flip packet (PatchedFlip NOP) of one frame, exclusive, "
           "to the next one, inclusive, plus what the draw recording thread ran for them\",";
    out += "\"summary\":" + Summary(produced) + ",\n\"events\":[\n";
    bool first = true;
    for (const auto& e : events) {
        out += first ? "" : ",\n";
        first = false;
        out += fmt::format("{{\"id\":{},\"kind\":\"{}\",\"t_us\":{:.1f},\"thread\":{}", e.id,
                           KindName(e.kind), e.t_ns / 1000.0, Escape(e.thread));
        if (e.cause) {
            out += fmt::format(",\"cause\":{}", e.cause);
        } else if (e.kind != Kind::Packet && e.kind != Kind::Submission &&
                   e.kind != Kind::CmdBuf) {
            out += ",\"cause\":null";
        }
        if (e.parent) {
            out += fmt::format(",\"parent\":{}", e.parent);
        }
        if (!e.context.empty()) {
            out += ",\"context\":" + Escape(e.context);
        }
        if (e.kind == Kind::Packet) {
            const u32 op = (e.words.empty() ? 0 : e.words[0] >> 8) & 0xff;
            const char* name = OpcodeName(op);
            const auto decoded = DecodePacket(e);
            out += fmt::format(",\"index\":{},\"addr\":{},\"queue\":{},\"op\":{},\"opcode\":{},"
                               "\"words\":{}",
                               e.index, Hex(e.guest), e.queue,
                               name ? Escape(name) : Escape(fmt::format("{:#x}", op)), op,
                               e.num_words);
            out += ",\"raw\":[";
            const size_t shown = std::min<size_t>(e.words.size(), 256);
            for (size_t i = 0; i < shown; ++i) {
                out += fmt::format("{}\"{:08x}\"", i ? "," : "", e.words[i]);
            }
            out += ']';
            if (shown < e.num_words) {
                out += ",\"raw_truncated\":true";
            }
            out += ",\"decoded\":{" + decoded.json + "}";
            if (!decoded.text.empty()) {
                out += ",\"text\":" + Escape(decoded.text);
            }
            if (!produced[e.id].empty()) {
                out += ",\"produced\":[";
                for (size_t i = 0; i < produced[e.id].size(); ++i) {
                    out += fmt::format("{}{}", i ? "," : "", produced[e.id][i]);
                }
                out += ']';
            }
        } else if (e.kind == Kind::Command && !produced[e.id].empty()) {
            out += ",\"produced\":[";
            for (size_t i = 0; i < produced[e.id].size(); ++i) {
                out += fmt::format("{}{}", i ? "," : "", produced[e.id][i]);
            }
            out += ']';
        }
        if (e.kind == Kind::PassEnd) {
            // What came right after the pass on the renderer side (the operation that needed
            // the pass closed, when the reason is generic).
            for (size_t j = (&e - events.data()) + 1; j < events.size(); ++j) {
                const Kind k = events[j].kind;
                if (k != Kind::Packet && k != Kind::Submission && k != Kind::CmdBuf &&
                    k != Kind::Command) {
                    out += fmt::format(",\"next_event\":{}", events[j].id);
                    break;
                }
            }
        }
        if (e.kind == Kind::PassBegin) {
            const auto& p = passes[e.pass];
            out += fmt::format(",\"pass_end\":{},\"draws\":{}",
                               p.end ? std::to_string(p.end) : "null", p.draws);
        }
        out += e.fields;
        out += '}';
    }
    out += "\n]}\n";

    const char* user = std::getenv("BB_GPU_USER_DIR");
    std::filesystem::path dir = std::filesystem::path(user && user[0] ? user : ".") / "captures" /
                                fmt::format("frame-{}", stamp);
    std::error_code ec;
    for (int i = 2; std::filesystem::exists(dir, ec) && i < 100; ++i) {
        dir.replace_filename(fmt::format("frame-{}-{}", stamp, i));
    }
    std::filesystem::create_directories(dir, ec);
    const auto path = dir / "frame.json";
    FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) {
        std::printf("Command capture: cannot write %s\n", path.string().c_str());
        BbOverlay::Warn("Frame capture failed", "cannot write " + path.string(), -1.0f);
    } else {
        std::fwrite(out.data(), 1, out.size(), f);
        std::fclose(f);
        u32 packet_count = 0;
        for (const auto& e : events) {
            packet_count += e.kind == Kind::Packet;
        }
        std::printf("Command capture: %s (%zu events, %u packets, %zu render passes, %.1f MB)\n",
                    path.string().c_str(), events.size(), packet_count, passes.size(),
                    out.size() / 1048576.0);
        BbOverlay::Warn("Frame captured", path.string(), -1.0f);
    }
    std::fflush(stdout);
    events.clear();
    events.shrink_to_fit();
    passes.clear();
    open_pass.clear();
    last_pass.clear();
    submissions.clear();
}

} // namespace

void Arm(const char* how) {
    u32 expected = Idle;
    if (!state.compare_exchange_strong(expected, Armed)) {
        std::printf("Command capture: %s ignored, a capture is still %s\n", how,
                    expected == Writing ? "being written" : "in progress");
        return;
    }
    {
        std::scoped_lock lk{mutex};
        trigger = how;
    }
    armed_flips.store(0, std::memory_order_relaxed);
    std::printf("Command capture: armed (%s); recording the next whole frame\n", how);
    std::fflush(stdout);
}

void OnVideoOutFlip() {
    // A stream without flip packets (flips submitted outside the command buffers) never
    // starts a capture: give up after ~10 s of flips instead of keeping the memos off.
    if (state.load(std::memory_order_relaxed) == Armed &&
        armed_flips.fetch_add(1, std::memory_order_relaxed) == 600) {
        u32 expected = Armed;
        if (state.compare_exchange_strong(expected, Idle)) {
            std::printf("Command capture: no flip packet in the command stream for 600 flips; "
                        "disarmed\n");
            BbOverlay::Warn("Frame capture cancelled", "no flip packet in the command stream",
                            -1.0f);
        }
    }
}

void BeginGuestCall(Call call) {
    guest_call = call;
    guest_serial = call_serial.fetch_add(1, std::memory_order_relaxed) + 1;
    guest_index = 0;
}

SubmitTag NextTag(const void* dcb, const void* ccb) {
    SubmitTag tag;
    tag.guest = reinterpret_cast<u64>(dcb);
    tag.guest_ccb = reinterpret_cast<u64>(ccb);
    tag.serial = guest_serial;
    tag.index = guest_index++;
    tag.call = guest_call;
    return tag;
}

u32 Packet(Cursor& cursor, const u32* words, u32 num_words) {
    gpu_thread = true;
    std::scoped_lock lk{mutex};
    if (state.load(std::memory_order_relaxed) != Recording) {
        return 0;
    }
    if (cursor.generation != generation || !cursor.id) {
        u32 parent = cursor.tag.parent;
        const bool top = cursor.kind == BufferKind::Dcb || cursor.kind == BufferKind::Ccb ||
                         cursor.kind == BufferKind::Acb;
        if (top && cursor.tag.serial) {
            auto [it, added] = submissions.try_emplace(cursor.tag.serial, 0);
            if (added) {
                Event* s = Add(Kind::Submission);
                if (!s) {
                    return 0;
                }
                static constexpr const char* calls[] = {"unknown", "sceGnmSubmitCommandBuffers",
                                                        "sceGnmSubmitAndFlipCommandBuffers",
                                                        "sceGnmDingDong (compute queue)"};
                s->fields = fmt::format(",\"call\":\"{}\",\"serial\":{}",
                                        calls[u32(cursor.tag.call)], cursor.tag.serial);
                it->second = s->id;
            }
            parent = it->second;
        }
        Event* b = Add(Kind::CmdBuf, parent);
        if (!b) {
            return 0;
        }
        static constexpr const char* kinds[] = {"dcb", "ccb", "ib", "ib_const", "acb", "acb_ib"};
        const u64 guest = cursor.kind == BufferKind::Dcb   ? cursor.tag.guest
                          : cursor.kind == BufferKind::Ccb ? cursor.tag.guest_ccb
                                                           : reinterpret_cast<u64>(cursor.data);
        b->guest = guest ? guest : reinterpret_cast<u64>(cursor.data);
        b->fields = fmt::format(",\"buffer\":\"{}\",\"addr\":{},\"size_dw\":{},\"queue\":{},"
                                "\"pair\":{}{}",
                                kinds[u32(cursor.kind)], Hex(b->guest), cursor.size_dw,
                                cursor.queue, cursor.tag.index,
                                b->guest != reinterpret_cast<u64>(cursor.data)
                                    ? ",\"read_from\":\"copy made at submission\""
                                    : "");
        cursor.id = b->id;
        cursor.generation = generation;
        cursor.packets = 0;
    }
    Event* e = Add(Kind::Packet, cursor.id);
    if (!e) {
        return 0;
    }
    u64 guest = cursor.kind == BufferKind::Dcb   ? cursor.tag.guest
                : cursor.kind == BufferKind::Ccb ? cursor.tag.guest_ccb
                                                 : 0;
    if (!guest) {
        guest = reinterpret_cast<u64>(cursor.data);
    }
    e->guest = guest + u64(words - cursor.data) * 4;
    e->index = cursor.packets++;
    e->queue = cursor.queue;
    e->num_words = num_words;
    e->words.assign(words, words + std::min<u32>(num_words, 1024));
    cause = e->id;
    return e->id;
}

void Command() {
    gpu_thread = true;
    std::scoped_lock lk{mutex};
    if (Event* e = Add(Kind::Command)) {
        e->cause = 0;
        e->fields = ",\"what\":\"a request another thread queued for the GPU command thread "
                    "(flip without EOP, guest memory sync)\"";
        cause = e->id;
    }
}

void OnFlipPacket(void (*drain)(void*), void* context) {
    const u32 s = state.load(std::memory_order_acquire);
    if (s == Armed) {
        // Work of earlier packets still queued for the draw recording thread is not this frame's.
        drain(context);
        std::scoped_lock lk{mutex};
        events.clear();
        passes.clear();
        open_pass.clear();
        last_pass.clear();
        submissions.clear();
        next_id = 1;
        ++generation;
        start_time = Clock::now();
        cause = 0;
        state.store(Recording, std::memory_order_release);
        return;
    }
    if (s == Recording) {
        // The flip packet's own work (the presenter taking the frame) runs on the draw
        // recording thread: drained before the capture ends.
        drain(context);
        std::string how;
        {
            std::scoped_lock lk{mutex};
            how = trigger;
            state.store(Writing, std::memory_order_release);
        }
        std::thread([how] {
            Common::SetCurrentThreadName("bb:CaptureWrite");
            Write(how);
            state.store(Idle, std::memory_order_release);
        }).detach();
    }
}

void Scope::Push(const char* label) noexcept {
    if (scope_depth < std::size(scopes)) {
        scopes[scope_depth] = label;
    }
    ++scope_depth;
}

void Scope::Pop() noexcept {
    if (scope_depth) {
        --scope_depth;
    }
}

void NoteTargets(const Target* colors, u32 num_colors, const Target* depth) {
    auto& p = pending_targets;
    p.colors.assign(colors, colors + num_colors);
    p.depth = depth ? *depth : Target{};
    p.valid = true;
}

void PassBegin(const Scheduler& scheduler, const RenderState& render_state,
               const vk::RenderingAttachmentInfo* colors, u32 num_colors,
               const vk::RenderingAttachmentInfo* depth,
               const vk::RenderingAttachmentInfo* stencil) {
    std::scoped_lock lk{mutex};
    Event* e = Add(Kind::PassBegin);
    if (!e) {
        return;
    }
    Pass pass;
    pass.begin = e->id;
    pass.scheduler = scheduler.capture_name;
    pass.width = render_state.width;
    pass.height = render_state.height;
    pass.layers = render_state.num_layers;
    const auto& pending = pending_targets;
    bool from_rasterizer = false;
    const auto find = [&](u64 view, bool is_depth) -> const Target* {
        if (!pending.valid || !view) {
            return nullptr;
        }
        if (is_depth) {
            return pending.depth.view == view ? &pending.depth : nullptr;
        }
        for (const auto& t : pending.colors) {
            if (t.view == view) {
                return &t;
            }
        }
        return nullptr;
    };
    const auto describe = [&](const vk::RenderingAttachmentInfo& a, const char* role, u32 slot,
                              bool is_depth) {
        const u64 view = std::bit_cast<u64>(static_cast<VkImageView>(a.imageView));
        const Target* t = find(view, is_depth);
        from_rasterizer |= t != nullptr;
        Attachment att{role, slot, view, u32(a.loadOp), u32(a.storeOp),
                       t ? BytesPerPixel(t->format) : 0, t ? t->samples : 1u};
        if (role[0] == 's' && t) {
            att.bytes_per_pixel = 1; // the stencil aspect of a depth/stencil format
        } else if (role[0] == 'd' && t) {
            const auto f = vk::Format(t->format);
            const bool d16 = f == vk::Format::eD16Unorm || f == vk::Format::eD16UnormS8Uint;
            att.bytes_per_pixel = d16 ? 2 : 4;
        }
        pass.attachments.push_back(att);
        std::string s = fmt::format("{{\"slot\":{},\"role\":\"{}\",\"load\":\"{}\","
                                    "\"store\":\"{}\",\"layout\":\"{}\"",
                                    slot, role, vk::to_string(a.loadOp), vk::to_string(a.storeOp),
                                    vk::to_string(a.imageLayout));
        if (t) {
            s += fmt::format(",\"addr\":{},\"format\":\"{}\",\"size\":[{},{}],\"mip\":{},"
                             "\"layer\":{},\"samples\":{}{}{}",
                             Hex(t->address), FormatName(t->format), t->width, t->height, t->mip,
                             t->layer, t->samples, t->display ? ",\"display\":true" : "",
                             t->proxy ? ",\"host_image\":\"proxy/redirect (drawn at the pass "
                                        "size, not the guest size)\""
                                      : "");
        } else {
            s += ",\"addr\":null,\"note\":\"host image (no guest target noted)\"";
        }
        if (a.loadOp == vk::AttachmentLoadOp::eClear) {
            const auto& c = a.clearValue;
            if (role[0] == 'c') {
                s += fmt::format(",\"clear\":[{},{},{},{}]", c.color.uint32[0], c.color.uint32[1],
                                 c.color.uint32[2], c.color.uint32[3]);
            } else if (role[0] == 'd') {
                s += fmt::format(",\"clear\":{}", c.depthStencil.depth);
            } else {
                s += fmt::format(",\"clear\":{}", c.depthStencil.stencil);
            }
        }
        return s + "}";
    };
    std::string atts = "[";
    u32 listed = 0;
    std::vector<u64> views;
    for (u32 i = 0; i < num_colors; ++i) {
        if (!colors[i].imageView) {
            continue;
        }
        atts += (listed++ ? "," : "") + describe(colors[i], "color", i, false);
        views.push_back(std::bit_cast<u64>(static_cast<VkImageView>(colors[i].imageView)));
    }
    if (depth) {
        atts += (listed++ ? "," : "") + describe(*depth, "depth", 0, true);
        views.push_back(std::bit_cast<u64>(static_cast<VkImageView>(depth->imageView)) | 1);
    }
    if (stencil) {
        atts += (listed++ ? "," : "") + describe(*stencil, "stencil", 0, true);
    }
    atts += "]";
    // Same targets as the previous pass of this scheduler: a candidate for merging.
    std::string same;
    if (const auto it = last_pass.find(&scheduler); it != last_pass.end()) {
        const Pass& prev = passes[it->second - 1];
        std::vector<u64> prev_views;
        for (const auto& a : prev.attachments) {
            if (a.role[0] != 's') {
                prev_views.push_back(a.view | (a.role[0] == 'd' ? 1 : 0));
            }
        }
        pass.same_targets = !views.empty() && prev_views == views;
        same = fmt::format(",\"previous_pass\":{},\"same_targets_as_previous\":{}", prev.begin,
                           pass.same_targets ? "true" : "false");
        if (pass.same_targets && prev.end_reason) {
            same += ",\"previous_ended_by\":" + Escape(prev.end_reason);
        }
    }
    e->fields = fmt::format(",\"scheduler\":\"{}\",\"origin\":{},\"area\":[{},{}],\"layers\":{},"
                            "\"attachments\":{}{}",
                            scheduler.capture_name,
                            from_rasterizer   ? "\"guest render targets (rasterizer)\""
                            : e->context.empty() ? "\"host pass (no guest targets noted)\""
                                                 : Escape(e->context),
                            render_state.width, render_state.height, render_state.num_layers, atts,
                            same);
    pending_targets.valid = false;
    e->pass = static_cast<u32>(passes.size());
    passes.push_back(std::move(pass));
    open_pass[&scheduler] = static_cast<u32>(passes.size());
    last_pass[&scheduler] = static_cast<u32>(passes.size());
}

void PassEnd(const Scheduler& scheduler, const char* reason) {
    std::scoped_lock lk{mutex};
    const u32 open = OpenPass(scheduler);
    Event* e = Add(Kind::PassEnd, open ? passes[open - 1].begin : 0);
    if (!e) {
        return;
    }
    e->label = reason ? reason : "unattributed (EndRendering without a reason)";
    if (open) {
        Pass& p = passes[open - 1];
        p.end = e->id;
        p.end_reason = e->label;
        p.end_cause = e->cause;
        e->fields = fmt::format(",\"scheduler\":\"{}\",\"pass\":{},\"reason\":{},\"draws\":{}",
                                scheduler.capture_name, p.begin, Escape(e->label), p.draws);
        open_pass.erase(&scheduler);
    } else {
        e->fields = fmt::format(",\"scheduler\":\"{}\",\"pass\":null,\"reason\":{},"
                                "\"note\":\"the pass began before the capture\"",
                                scheduler.capture_name, Escape(e->label));
    }
}

void Draw(const Scheduler& scheduler, const DrawInfo& info) {
    std::scoped_lock lk{mutex};
    const u32 open = OpenPass(scheduler);
    Event* e = Add(Kind::Draw, open ? passes[open - 1].begin : 0);
    if (!e) {
        textures.clear();
        buffers.clear();
        return;
    }
    if (open) {
        ++passes[open - 1].draws;
    }
    static constexpr const char* kinds[] = {"direct", "indexed", "indirect", "indexed indirect"};
    static constexpr const char* stages[] = {"ps", "hs", "ds", "vs", "gs", "cs"};
    std::string shaders = "{";
    bool first = true;
    for (u32 i = 0; i < 6; ++i) {
        if (info.shaders[i]) {
            shaders += fmt::format("{}\"{}\":\"{:016x}\"", first ? "" : ",", stages[i],
                                   info.shaders[i]);
            first = false;
        }
    }
    shaders += "}";
    e->fields = fmt::format(",\"pass\":{},\"type\":\"{}\",\"pipeline\":\"{:016x}\",\"shaders\":{},"
                            "\"count\":{},\"instances\":{},\"first_vertex\":{},"
                            "\"first_instance\":{}",
                            open ? std::to_string(passes[open - 1].begin) : "null",
                            kinds[info.kind & 3], info.pipeline, shaders, info.count,
                            info.instances, info.first_vertex, info.first_instance);
    if (info.indirect) {
        e->fields += fmt::format(",\"indirect_args\":{},\"stride\":{}", Hex(info.indirect),
                                 info.stride);
        if (info.indirect_count) {
            e->fields += ",\"indirect_count\":" + Hex(info.indirect_count);
        }
    }
    e->fields += Bindings();
}

void Dropped(const char* why) {
    std::scoped_lock lk{mutex};
    Event* e = Add(Kind::Dropped);
    textures.clear();
    buffers.clear();
    if (!e) {
        return;
    }
    e->label = why;
    e->fields = ",\"reason\":" + Escape(why);
}

void Dispatch(const DispatchInfo& info) {
    std::scoped_lock lk{mutex};
    Event* e = Add(Kind::Dispatch);
    if (!e) {
        textures.clear();
        buffers.clear();
        return;
    }
    e->fields = fmt::format(",\"pipeline\":\"{:016x}\",\"shaders\":{{\"cs\":\"{:016x}\"}},"
                            "\"groups\":[{},{},{}]",
                            info.pipeline, info.shader, info.groups[0], info.groups[1],
                            info.groups[2]);
    if (info.indirect) {
        e->fields += ",\"indirect_args\":" + Hex(info.indirect);
    }
    e->fields += Bindings();
}

void Texture(const VideoCore::ImageInfo& info, bool storage) {
    if (textures.size() < 64) {
        textures.push_back({info.guest_address, u32(info.pixel_format), info.size.width,
                            info.size.height, info.resources.levels, info.resources.layers,
                            storage});
    }
}

void BoundBuffer(char kind, VAddr address, u64 size, u32 stride, bool written) {
    if (buffers.size() < 64) {
        buffers.push_back({kind, address, size, stride, written});
    }
}

void Copy(const char* op, Endpoint src, Endpoint dst, u64 bytes, u32 regions) {
    std::scoped_lock lk{mutex};
    Event* e = Add(Kind::Copy);
    if (!e) {
        return;
    }
    const auto describe = [](const Endpoint& p) -> std::string {
        if (p.image) {
            const auto& i = p.image->info;
            return fmt::format("{{\"image\":{},\"format\":\"{}\",\"size\":[{},{}],"
                               "\"guest_size\":{}}}",
                               Hex(i.guest_address), FormatName(u32(i.pixel_format)),
                               i.size.width, i.size.height, i.guest_size);
        }
        if (p.buffer) {
            const VAddr base = p.buffer->CpuAddr();
            return base ? fmt::format("{{\"buffer\":{}}}", Hex(base + p.offset))
                        : std::string("{\"buffer\":\"host (staging/stream)\"}");
        }
        return "null";
    };
    e->label = op;
    e->bytes = bytes;
    e->fields = fmt::format(",\"op\":\"{}\",\"src\":{},\"dst\":{},\"bytes\":{},\"regions\":{}", op,
                            describe(src), describe(dst), bytes, regions);
}

void Transition(const VideoCore::ImageInfo& info, u32 old_layout, u32 new_layout) {
    if (transitions.size() < 64) {
        transitions.push_back(
            {info.guest_address, u32(info.pixel_format), old_layout, new_layout});
    }
}

void Barrier(u32 image_barriers, bool memory) {
    std::scoped_lock lk{mutex};
    Event* e = Add(Kind::Barrier);
    if (!e) {
        transitions.clear();
        return;
    }
    e->value = image_barriers;
    std::string list = "[";
    for (size_t i = 0; i < transitions.size(); ++i) {
        const auto& t = transitions[i];
        list += fmt::format("{}{{\"image\":{},\"format\":\"{}\",\"from\":\"{}\",\"to\":\"{}\"}}",
                            i ? "," : "", Hex(t.address), FormatName(t.format),
                            vk::to_string(vk::ImageLayout(t.old_layout)),
                            vk::to_string(vk::ImageLayout(t.new_layout)));
    }
    list += "]";
    transitions.clear();
    e->fields = fmt::format(",\"image_barriers\":{},\"memory_barrier\":{},\"images\":{}",
                            image_barriers, memory ? "true" : "false", list);
}

void Submit(const Scheduler& scheduler, u64 tick, u32 waits, u32 signals) {
    std::scoped_lock lk{mutex};
    if (Event* e = Add(Kind::Submit)) {
        e->fields = fmt::format(",\"scheduler\":\"{}\",\"tick\":{},\"wait_semaphores\":{},"
                                "\"signal_semaphores\":{}",
                                scheduler.capture_name, tick, waits, signals);
    }
}

void GpuWait(const Scheduler& scheduler, u64 tick, u64 waited_ns, bool flushed) {
    std::scoped_lock lk{mutex};
    if (Event* e = Add(Kind::GpuWait)) {
        e->value = waited_ns;
        e->fields = fmt::format(",\"scheduler\":\"{}\",\"tick\":{},\"waited_us\":{:.1f},"
                                "\"submitted_first\":{}",
                                scheduler.capture_name, tick, waited_ns / 1000.0,
                                flushed ? "true" : "false");
    }
}

void Present(VAddr address, u32 width, u32 height, bool upscaled) {
    std::scoped_lock lk{mutex};
    if (Event* e = Add(Kind::Present)) {
        e->fields = fmt::format(",\"display_buffer\":{},\"size\":[{},{}],\"upscaled\":{}",
                                Hex(address), width, height, upscaled ? "true" : "false");
    }
}

void NoteFrameStats(double fps, double worst_ms, double draws_per_frame) {
    stats_fps.store(fps, std::memory_order_relaxed);
    stats_worst.store(worst_ms, std::memory_order_relaxed);
    stats_draws.store(draws_per_frame, std::memory_order_relaxed);
}

} // namespace Vulkan::CmdCapture
