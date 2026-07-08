/* qtmesh_rip.h — fork-internal hook API for the QtMeshEditor rip side channel.
 *
 * Everything here compiles to nothing when HAVE_QTMESH_RIP is not defined.
 * When it is defined but no host interface is registered (or capture is
 * disarmed) the hot-path hooks reduce to one predictable branch.
 */

#ifndef QTMESH_RIP_H
#define QTMESH_RIP_H

#ifdef HAVE_QTMESH_RIP

#include "qtmesh_rip_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Hot-path armed check. Nonzero while a host iface is registered AND capture
 * is armed. Single-threaded with retro_run — plain int is fine. */
extern int qtmesh_rip_armed_flag;
#define qtmesh_rip_armed() (qtmesh_rip_armed_flag)

/* GTE capture (#814): append one record to the ring. Fills rec->frame and
 * rec->seq. Returns the ring index of the stored record. Zero allocation,
 * zero locks — called from the GTE inside retro_run only. */
uint32_t qtmesh_rip_record_gte(qtmesh_rip_gte_record *rec);

/* GP0 hook (#815): called from ProcessFIFO after the command words (and their
 * PGXP command-buffer shadows) have been gathered, immediately before the
 * command dispatch. `cb`/`len` are the words of this ProcessFIFO invocation
 * (a full command, or the second fragment of a quad / a polyline segment).
 * `cc` is the effective command byte (GPU.InCmd_CC for continuations). */
void qtmesh_rip_on_gp0_words(const uint32_t *cb, uint32_t len,
                             int is_quad_continuation, int is_pline_continuation,
                             uint32_t cc);

/* Frame boundary: flush GTE records + fire on_frame_end, advance the frame
 * counter. Called once at the end of retro_run. */
void qtmesh_rip_frame_end(void);

/* Reset the frame counter / pending state (retro_load_game, retro_reset). */
void qtmesh_rip_reset(void);

/* PGXP mode adjustment: remembers the frontend-requested modes and returns
 * them ORed with MEMORY|CPU|GTE|TEXTURE_CORRECTION while armed, so value
 * tracking is complete regardless of the user-facing PGXP core option. The
 * user's modes are restored on disarm (qtmesh_rip_set_armed re-applies). */
uint32_t qtmesh_rip_adjust_pgxp_modes(uint32_t requested_modes);

#ifdef __cplusplus
} /* extern "C" */
#endif

#else /* !HAVE_QTMESH_RIP */

#define qtmesh_rip_armed() 0
#define qtmesh_rip_on_gp0_words(cb, len, q, p, cc) ((void)0)
#define qtmesh_rip_frame_end() ((void)0)
#define qtmesh_rip_reset() ((void)0)
#define qtmesh_rip_adjust_pgxp_modes(m) (m)

#endif /* HAVE_QTMESH_RIP */

#endif /* QTMESH_RIP_H */
