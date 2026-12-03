// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: command list capture. A key in the game window (BB_CAPTURE_KEY, default F9) or the
// trigger file (BB_CAPTURE_TRIGGER) records the next whole frame, from one flip packet in the
// PS4 command stream to the next: the submissions, command buffers and PM4 packets the GPU
// command thread decoded, and what the renderer made of them on the Vulkan side (render passes
// with their load/store operations and the reason each one ended, draws, dispatches, copies,
// barriers, queue submissions, waits on the GPU). Every renderer event names the packet that
// caused it; frame.json in <user>/captures/frame-<time>/ is read by tools/frame-viewer.
//
// Idle cost: one relaxed atomic load where a hook sits on a hot path (On()), and the draw
// pipe's packet header carries the causing packet's id (vk_draw_pipe.h). While a capture is
// armed or recording the renderer's memo fast paths are off (FrameCapture::Active), so every
// draw reports its bindings; the Vulkan commands recorded stay the same.

#pragma once

#include <atomic>
#include <cstddef>

#include "common/types.h"

namespace VideoCore {
struct ImageInfo;
struct Buffer;
struct Image;
} // namespace VideoCore

namespace vk {
struct RenderingAttachmentInfo;
}

namespace Vulkan {

class Scheduler;
struct RenderState;

namespace CmdCapture {

enum State : u32 { Idle, Armed, Recording, Writing };
inline std::atomic<u32> state{Idle};

/// The capture id of what the current thread is doing for the renderer: the PM4 packet being
/// decoded (GPU command thread), the packet a draw pipe entry came from (draw recording thread),
/// a queued GPU command; 0 for none (another thread).
inline thread_local u32 cause = 0;

/// Hot paths: whether events are being recorded.
[[nodiscard]] inline bool On() noexcept {
    return state.load(std::memory_order_relaxed) == Recording;
}
/// Armed or recording (memo fast paths are off).
[[nodiscard]] inline bool Pending() noexcept {
    const u32 s = state.load(std::memory_order_relaxed);
    return s == Armed || s == Recording;
}

/// Any thread: captures the next whole frame. `how` names the trigger in frame.json.
void Arm(const char* how);
/// VideoOut thread, per flip: gives up an armed capture that never saw a flip packet.
void OnVideoOutFlip();

// ---- PS4 side ----

/// The sceGnm call a command buffer came with.
enum class Call : u8 { Unknown, SubmitCommandBuffers, SubmitAndFlip, DingDong };

/// What the GPU command thread needs to know about a buffer it decodes: the guest address (the
/// thread may read a copy made at submission) and where it came from.
struct SubmitTag {
    u64 guest = 0;     ///< guest address of the draw (or compute) command buffer
    u64 guest_ccb = 0; ///< guest address of the constant command buffer
    u32 serial = 0;    ///< sceGnm call number (0: a nested buffer)
    u32 parent = 0;    ///< nested buffers: capture id of the IndirectBuffer packet
    u16 index = 0;     ///< dcb/ccb pair within the call
    Call call = Call::Unknown;
};

/// Guest thread, at a sceGnm submission call (before its SubmitGfx/SubmitAsc calls).
void BeginGuestCall(Call call);
/// Guest thread (SubmitGfx/SubmitAsc): the tag of the next buffer of the current call.
SubmitTag NextTag(const void* dcb, const void* ccb);

enum class BufferKind : u8 { Dcb, Ccb, Ib, IbConst, Acb, AcbIb };

/// Per decoded buffer (a coroutine local): the buffer's node in the capture, made at its first
/// recorded packet.
struct Cursor {
    BufferKind kind;
    const u32* data; ///< the words the GPU thread reads
    u32 size_dw;
    SubmitTag tag;
    s32 queue = 0;
    u32 id = 0;
    u32 generation = 0;
    u32 packets = 0;
};

/// GPU command thread, at every type-3 packet while On(): records it; it becomes the cause of
/// what follows. Returns its id (the parent of a nested buffer).
u32 Packet(Cursor& cursor, const u32* words, u32 num_words);

/// GPU command thread, at a flip packet while Pending(): the frame boundary. `drain` runs the
/// draw recording thread dry, so a capture holds exactly the work of one frame.
void OnFlipPacket(void (*drain)(void*), void* context);

/// GPU command thread: a queued command (another thread's request) is about to run.
void Command();

/// The renderer's reason for what the current thread does (a guest memory sync, a present):
/// attached to the events recorded inside. Costs a flag test when not recording.
class Scope {
public:
    explicit Scope(const char* label) noexcept : pushed{On()} {
        if (pushed) {
            Push(label);
        }
    }
    ~Scope() {
        if (pushed) {
            Pop();
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    static void Push(const char* label) noexcept;
    static void Pop() noexcept;
    bool pushed;
};

// ---- Renderer side (call only when On()) ----

/// A guest target of the pass the rasterizer is about to begin (BeginRenderingFull).
struct Target {
    u64 view = 0; ///< VkImageView of the attachment (matched in Scheduler::BeginRendering)
    VAddr address = 0;
    u32 format = 0; ///< vk::Format
    u32 width = 0, height = 0;
    u16 mip = 0, layer = 0;
    u8 samples = 1;
    bool display = false;
    bool proxy = false; ///< drawn into a host image standing for it (scene proxy, upscaler)
};
void NoteTargets(const Target* colors, u32 num_colors, const Target* depth);

/// Scheduler::BeginRendering, when a new render pass starts: the attachments as passed to
/// vkCmdBeginRendering.
void PassBegin(const Scheduler& scheduler, const RenderState& render_state,
               const vk::RenderingAttachmentInfo* colors, u32 num_colors,
               const vk::RenderingAttachmentInfo* depth,
               const vk::RenderingAttachmentInfo* stencil);
/// Scheduler::EndRendering, when a pass is open.
void PassEnd(const Scheduler& scheduler, const char* reason);

struct DrawInfo {
    u8 kind = 0; ///< 0 direct, 1 indexed, 2 indirect, 3 indexed indirect
    u64 pipeline = 0;
    u64 shaders[6]{}; ///< by Shader::SwStage (fs, tcs, tes, vs, gs, cs)
    u32 count = 0;    ///< indices or vertices (direct), max draw count (indirect)
    u32 instances = 0;
    u32 first_vertex = 0, first_instance = 0;
    VAddr indirect = 0, indirect_count = 0;
    u32 stride = 0;
};
void Draw(const Scheduler& scheduler, const DrawInfo& info);
/// A draw or dispatch packet that recorded no draw: why.
void Dropped(const char* why);

struct DispatchInfo {
    u64 pipeline = 0;
    u64 shader = 0;
    u32 groups[3]{};
    VAddr indirect = 0;
};
void Dispatch(const DispatchInfo& info);

/// Bindings of the next draw or dispatch (this thread).
void Texture(const VideoCore::ImageInfo& info, bool storage);
/// kind: 'v' vertex, 'i' index, 's' storage/uniform (V#), 'c' constant ring copy, 'u' user data.
void BoundBuffer(char kind, VAddr address, u64 size, u32 stride, bool written);

/// One end of a transfer.
struct Endpoint {
    const VideoCore::Buffer* buffer = nullptr;
    u64 offset = 0;
    const VideoCore::Image* image = nullptr;
};
void Copy(const char* op, Endpoint src, Endpoint dst, u64 bytes, u32 regions);

/// Runtime::Transit added barriers for an image; FlushBarriers then records them.
void Transition(const VideoCore::ImageInfo& info, u32 old_layout, u32 new_layout);
void Barrier(u32 image_barriers, bool memory);

void Submit(const Scheduler& scheduler, u64 tick, u32 waits, u32 signals);
void GpuWait(const Scheduler& scheduler, u64 tick, u64 waited_ns, bool flushed);
/// The flipped buffer the presenter takes (PrepareFrame).
void Present(VAddr address, u32 width, u32 height, bool upscaled);

/// Any thread: the last "Frame stats" values (BB_FRAME_STATS), for the summary.
void NoteFrameStats(double fps, double worst_ms, double draws_per_frame);

} // namespace CmdCapture
} // namespace Vulkan
