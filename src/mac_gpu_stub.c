/* macOS stage 1 (build-mac.sh): the GPU library (gpu/, libbbgpu) is not built. These stand in
 * for its C interface (gpu/bbgpu.h) so the loader runs the game's CPU side with --cpu-only.
 * Each one does what the real library does without a window: nothing, or "not provided". Kernel
 * event queues (bbgpu_register_kernel/bbgpu_resolve) are missing with it: the game stops at the
 * first import the GPU library would have provided (probe.c unresolved()). */
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "gpu/bbgpu.h"

int vulkan_smoke(void) { return 1; } /* src/vulkan_smoke.c needs the Vulkan headers */

void bbgpu_register_kernel(void) {}
void bbnet_configure(const char *app0, const char *serial, const char *title, const char *app_ver) {
    (void)app0; (void)serial; (void)title; (void)app_ver;
}
void bbnet_initialize(void) {}
void bbgpu_hang_set_image(unsigned char *image, uint64_t size) { (void)image; (void)size; }
void bbgpu_frame_rate_patch(unsigned char *image, uint64_t size) { (void)image; (void)size; }
int bbgpu_init(const BbGpuConfig *config) { (void)config; return -1; } /* --cpu-only never calls it */
void bbgpu_main_thread_run(void) { for (;;) pause(); } /* no window: the main thread only waits */
uintptr_t bbgpu_resolve(const char *scoped_nid) { (void)scoped_nid; return 0; }
int bbgpu_handle_fault(void *ucontext, void *address) { (void)ucontext; (void)address; return 0; }
void bbgpu_dump_guest_writes(void *ucontext) { (void)ucontext; }
/* No window: the IME dialog completes at once with the initial text (runtime_services.c). */
int bbgpu_text_input_begin(const char *initial_utf8, const char *prompt_utf8) { (void)initial_utf8; (void)prompt_utf8; return 0; }
int bbgpu_text_input_poll(char *out_utf8, uint64_t size) { if (size) out_utf8[0]=0; return 2; }
void bbgpu_text_input_cancel(void) {}
int bbgpu_overlay_captures_input(void) { return 0; }
void bbgpu_pc_menu_set_image(unsigned char *base) { (void)base; }
void bbgpu_pc_menu_prepare(unsigned char *base) { (void)base; }
/* Reached only through the PC Settings patches (pc_menu.py), not applied in this stage. */
int bbgpu_pc_menu_add_line(void *list) { (void)list; return 0; }
int bbgpu_pc_menu_hide(void *movie) { (void)movie; return 0; }
int bbgpu_pc_menu_button_text(void *page) { (void)page; return 0; }
int bbgpu_pc_menu_question(void *page) { (void)page; return 0; }
int bbgpu_pc_menu_yes(void *page) { (void)page; return 0; }
int bbgpu_audio_muted(void) { return 0; }
void bbgpu_trophy_unlocked(int id) { (void)id; }
void bbgpu_prompts_configure_pad(const char *const *buttons, int count) { (void)buttons; (void)count; }
void bbgpu_prompts_configure(const char *const *inputs, int count) { (void)inputs; (void)count; }
void bbgpu_mouse_take(BbMouseInput *out) { memset(out,0,sizeof(*out)); }
void bbgpu_input_configure(int mouse_mode_available, int32_t toggle_scancode, int32_t reload_scancode) {
    (void)mouse_mode_available; (void)toggle_scancode; (void)reload_scancode;
}
int bbgpu_input_reload_requested(void) { return 0; }
void bbgpu_mouse_camera_configure(int direct, float sensitivity, float scale_x, float scale_y, int sync) {
    (void)direct; (void)sensitivity; (void)scale_x; (void)scale_y; (void)sync;
}
unsigned bbgpu_symbol_count(void) { return 0; }
void bbgpu_input_note_read(void); /* gpu/shim/bbgpu.cpp: input freshness log (runtime_pad.c) */
void bbgpu_input_note_read(void) {}
