/* rbx_log.h - the run log's writer, the freeze and late-frame reports, [LEVEL] (rbx_log.c). */
#ifndef RBX_LOG_H
#define RBX_LOG_H
#include <stdint.h>
#include <wchar.h>

/* Frames later than 50 / 100 / 250 ms since the game started (rbx_d3d11.c counts them at each flip). */
typedef struct {
    unsigned frames, ms, over50, over100, over250, worst_ms;
    unsigned worst_recent_ms;       /* since the last rbx_gpu_late_frames_reset_recent() */
} RbxLateFrames;
void rbx_gpu_late_frames(RbxLateFrames *out);
void rbx_gpu_late_frames_reset_recent(void);

int  rbx_log_open(const char *path);            /* stderr -> pipe -> writer thread -> path; 0 if no file */
void rbx_log_flush(unsigned ms);                /* wait until what was printed is in the file */
void rbx_log_exit(const char *why);             /* the session line and a flush, before the process is ended */
void rbx_log_watch(volatile uint32_t *guest_esp); /* on the game's thread, before its entry point */
void rbx_log_file_opened(const wchar_t *path);  /* every file the game opens: [LEVEL] on a new level */
#endif
