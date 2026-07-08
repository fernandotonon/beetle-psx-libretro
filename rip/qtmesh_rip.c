/* qtmesh_rip.c — QtMeshEditor rip side channel (issues #813/#814/#815).
 *
 * Owns the host interface registration, the armed flag, the GTE record ring
 * and the GP0 command re-assembly + per-vertex PGXP shadow harvest. All entry
 * points run single-threaded inside retro_run(); no locking anywhere.
 */

#ifdef HAVE_QTMESH_RIP

#include "qtmesh_rip.h"

#include "../pgxp/pgxp_main.h"
#include "../pgxp/pgxp_gpu.h"
#include "../pgxp/pgxp_value.h"

#include <string.h>

/* ABI layout guards (mirrored host-side). Any change here is an ABI break
 * and must bump QTMESH_RIP_ABI_VERSION. */
typedef char qtmesh_rip_assert_shadow_size[(sizeof(qtmesh_rip_vertex_shadow) == 20) ? 1 : -1];
typedef char qtmesh_rip_assert_record_size[(sizeof(qtmesh_rip_gte_record) == 88) ? 1 : -1];

/* ------------------------------------------------------------------ */
/* Interface + armed state                                             */
/* ------------------------------------------------------------------ */

int qtmesh_rip_armed_flag = 0;

static qtmesh_rip_host_iface s_iface;
static int s_iface_registered = 0;
static int s_armed_requested = 0;

/* Frontend-requested PGXP modes, remembered so disarm can restore them. */
static uint32_t s_user_pgxp_modes = 0;
static int s_user_pgxp_modes_known = 0;

/* Frame counter: increments once per retro_run, reset on load/reset. */
static uint32_t s_frame = 0;

/* ------------------------------------------------------------------ */
/* GTE record ring (#814)                                              */
/* ------------------------------------------------------------------ */

#define QTMESH_RIP_GTE_RING_BITS 16u
#define QTMESH_RIP_GTE_RING_SIZE (1u << QTMESH_RIP_GTE_RING_BITS)
#define QTMESH_RIP_GTE_RING_MASK (QTMESH_RIP_GTE_RING_SIZE - 1u)

static qtmesh_rip_gte_record s_gte_ring[QTMESH_RIP_GTE_RING_SIZE];
static uint32_t s_gte_seq = 0;        /* total records ever written */
static uint32_t s_gte_flushed = 0;    /* seq up to which we've flushed */

/* ------------------------------------------------------------------ */
/* GP0 quad re-assembly state (#815)                                   */
/* ------------------------------------------------------------------ */

#define QTMESH_RIP_MAX_GP0_WORDS 16u

static uint32_t s_pend_words[QTMESH_RIP_MAX_GP0_WORDS];
static uint32_t s_pend_word_count = 0;
static qtmesh_rip_vertex_shadow s_pend_shadows[4];
static uint32_t s_pend_shadow_count = 0;
static int s_pend_active = 0;
static uint32_t s_pend_cc = 0;

static void clear_pending(void)
{
   s_pend_active = 0;
   s_pend_word_count = 0;
   s_pend_shadow_count = 0;
   s_pend_cc = 0;
}

static void update_armed_flag(void)
{
   qtmesh_rip_armed_flag = (s_iface_registered && s_armed_requested) ? 1 : 0;
   if (!qtmesh_rip_armed_flag)
      clear_pending();
}

/* ------------------------------------------------------------------ */
/* Exported ABI                                                        */
/* ------------------------------------------------------------------ */

uint32_t qtmesh_rip_abi_version(void)
{
   return QTMESH_RIP_ABI_VERSION;
}

int qtmesh_rip_set_interface(const qtmesh_rip_host_iface *iface)
{
   if (!iface)
   {
      memset(&s_iface, 0, sizeof(s_iface));
      s_iface_registered = 0;
      update_armed_flag();
      return 0;
   }

   if (iface->abi_version != QTMESH_RIP_ABI_VERSION)
      return 1;

   s_iface = *iface;
   s_iface_registered = 1;
   s_gte_flushed = s_gte_seq;
   update_armed_flag();
   return 0;
}

void qtmesh_rip_set_armed(int armed)
{
   s_armed_requested = armed ? 1 : 0;
   update_armed_flag();

   /* Re-apply PGXP modes so armed sessions get full value tracking and
    * disarmed sessions run exactly what the user configured. */
   if (s_user_pgxp_modes_known)
      PGXP_SetModes(qtmesh_rip_adjust_pgxp_modes(s_user_pgxp_modes));
}

/* ------------------------------------------------------------------ */
/* PGXP mode adjustment                                                */
/* ------------------------------------------------------------------ */

uint32_t qtmesh_rip_adjust_pgxp_modes(uint32_t requested_modes)
{
   s_user_pgxp_modes = requested_modes;
   s_user_pgxp_modes_known = 1;

   if (qtmesh_rip_armed_flag)
      return requested_modes | PGXP_MODE_MEMORY | PGXP_MODE_CPU | PGXP_MODE_GTE
             | PGXP_TEXTURE_CORRECTION;
   return requested_modes;
}

/* ------------------------------------------------------------------ */
/* GTE records                                                         */
/* ------------------------------------------------------------------ */

uint32_t qtmesh_rip_record_gte(qtmesh_rip_gte_record *rec)
{
   uint32_t idx = s_gte_seq & QTMESH_RIP_GTE_RING_MASK;
   rec->frame = s_frame;
   rec->seq = s_gte_seq;
   s_gte_ring[idx] = *rec;
   s_gte_seq++;
   return idx;
}

static void flush_gte_records(void)
{
   uint32_t pendingCount;

   if (!s_iface_registered || !s_iface.on_gte_records)
   {
      s_gte_flushed = s_gte_seq;
      return;
   }

   pendingCount = s_gte_seq - s_gte_flushed;
   if (pendingCount == 0)
      return;

   /* If the ring wrapped intra-frame only the newest QTMESH_RIP_GTE_RING_SIZE
    * records survive. Effectively unreachable for real scenes (<= 3 records
    * per prim); flush what we have. */
   if (pendingCount > QTMESH_RIP_GTE_RING_SIZE)
      pendingCount = QTMESH_RIP_GTE_RING_SIZE;

   {
      uint32_t startSeq = s_gte_seq - pendingCount;
      uint32_t startIdx = startSeq & QTMESH_RIP_GTE_RING_MASK;

      if (startIdx + pendingCount <= QTMESH_RIP_GTE_RING_SIZE)
      {
         s_iface.on_gte_records(s_iface.ctx, &s_gte_ring[startIdx], pendingCount);
      }
      else
      {
         uint32_t firstChunk = QTMESH_RIP_GTE_RING_SIZE - startIdx;
         s_iface.on_gte_records(s_iface.ctx, &s_gte_ring[startIdx], firstChunk);
         s_iface.on_gte_records(s_iface.ctx, &s_gte_ring[0], pendingCount - firstChunk);
      }
   }

   s_gte_flushed = s_gte_seq;
}

/* ------------------------------------------------------------------ */
/* GP0 draw hook                                                       */
/* ------------------------------------------------------------------ */

/* Build a vertex shadow from the PGXP command-buffer entry at `cbPos`,
 * validating against the raw packet word. Mirrors the validity logic of
 * PGXP_GetVertex (flags VALID_01 + exact u32 match); the vertex cache is
 * deliberately not consulted (cached entries carry no provenance). */
static void build_vertex_shadow(qtmesh_rip_vertex_shadow *out, uint32_t cbPos,
                                uint32_t psxWord)
{
   const PGXP_value *v = PGXP_ReadCB(cbPos);
   int validXy = v && ((v->flags & VALID_01) == VALID_01) && (v->value == psxWord);
   int validW = validXy && ((v->flags & VALID_2) == VALID_2);
   /* rip_tag semantics: 0 = untagged, otherwise GTE ring index + 1. */
   int validTag = validXy && v->rip_tag != 0;

   out->sx = validXy ? v->x : 0.0f;
   out->sy = validXy ? v->y : 0.0f;
   out->w = validW ? v->z : 0.0f;
   out->flags = (validXy ? QTMESH_RIP_SHADOW_XY_VALID : 0u)
                | (validW ? QTMESH_RIP_SHADOW_W_VALID : 0u)
                | (validTag ? QTMESH_RIP_SHADOW_TAG_VALID : 0u);
   out->gte_record = validTag ? (v->rip_tag - 1u) : UINT32_MAX;
}

static void emit_draw(const uint32_t *words, uint32_t wordCount,
                      const qtmesh_rip_vertex_shadow *verts, uint32_t vertCount)
{
   if (s_iface_registered && s_iface.on_gp0_draw)
      s_iface.on_gp0_draw(s_iface.ctx, words, wordCount, verts, vertCount);
}

void qtmesh_rip_on_gp0_words(const uint32_t *cb, uint32_t len,
                             int is_quad_continuation, int is_pline_continuation,
                             uint32_t cc)
{
   if (!qtmesh_rip_armed_flag || len == 0 || len > QTMESH_RIP_MAX_GP0_WORDS)
      return;

   /* Polyline continuation segments are not deliverable as self-contained
    * packets and the host ignores lines — skip them. */
   if (is_pline_continuation)
      return;

   if (is_quad_continuation)
   {
      /* Second fragment of a 4-vertex polygon: [color4?][vertex4][uv4?]. */
      uint32_t vtxPos;

      if (!s_pend_active || cc != s_pend_cc)
      {
         clear_pending();
         return;
      }

      if (s_pend_word_count + len > QTMESH_RIP_MAX_GP0_WORDS)
      {
         clear_pending();
         return;
      }

      memcpy(&s_pend_words[s_pend_word_count], cb, len * sizeof(uint32_t));
      s_pend_word_count += len;

      vtxPos = (cc & 0x10u) ? 1u : 0u; /* gouraud: color word precedes vertex */
      if (vtxPos < len && s_pend_shadow_count < 4)
      {
         build_vertex_shadow(&s_pend_shadows[s_pend_shadow_count], vtxPos, cb[vtxPos]);
         s_pend_shadow_count++;
      }

      emit_draw(s_pend_words, s_pend_word_count, s_pend_shadows, s_pend_shadow_count);
      clear_pending();
      return;
   }

   /* A fresh command arriving while a quad fragment is pending means the
    * continuation never came (e.g. GP1 command-buffer reset) — drop it. */
   if (s_pend_active)
      clear_pending();

   cc = cb[0] >> 24;

   if (cc >= 0x20 && cc <= 0x3F)
   {
      /* Polygons. Packet layout per vertex v (color word doubles as the
       * command word for v0): vertex word index = v * stride + 1 with
       * stride = 1 + textured + gouraud. */
      uint32_t textured = (cc & 0x04u) ? 1u : 0u;
      uint32_t gouraud = (cc & 0x10u) ? 1u : 0u;
      uint32_t stride = 1u + textured + gouraud;
      int isQuad = (cc & 0x08u) != 0;
      qtmesh_rip_vertex_shadow shadows[4];
      uint32_t v;

      for (v = 0; v < 3; v++)
      {
         uint32_t pos = v * stride + 1u;
         if (pos >= len)
            return; /* malformed / truncated — should not happen */
         build_vertex_shadow(&shadows[v], pos, cb[pos]);
      }

      if (isQuad)
      {
         /* Stash — the 4th vertex arrives via the INCMD_QUAD continuation.
          * Shadows must be harvested NOW: the continuation overwrites the
          * PGXP command buffer. */
         memcpy(s_pend_words, cb, len * sizeof(uint32_t));
         s_pend_word_count = len;
         memcpy(s_pend_shadows, shadows, 3 * sizeof(shadows[0]));
         s_pend_shadow_count = 3;
         s_pend_active = 1;
         s_pend_cc = cc;
         return;
      }

      emit_draw(cb, len, shadows, 3);
      return;
   }

   if (cc >= 0x60 && cc <= 0x7F)
   {
      /* Sprites/rects: one vertex word at index 1. */
      qtmesh_rip_vertex_shadow shadow;
      if (len < 2)
         return;
      build_vertex_shadow(&shadow, 1, cb[1]);
      emit_draw(cb, len, &shadow, 1);
      return;
   }

   if (cc >= 0x40 && cc <= 0x5F)
   {
      /* Lines: delivered for stream completeness; the host may ignore them.
       * Only the initial command is delivered (polyline continuations are
       * skipped above). */
      emit_draw(cb, len, NULL, 0);
      return;
   }

   if (cc >= 0xE1 && cc <= 0xE6)
   {
      /* Draw-environment words, delivered in submission order so the host
       * sees per-draw state changes exactly where they happened. */
      emit_draw(cb, len, NULL, 0);
      return;
   }
}

/* ------------------------------------------------------------------ */
/* Frame boundary + reset                                              */
/* ------------------------------------------------------------------ */

void qtmesh_rip_frame_end(void)
{
   if (!s_iface_registered)
   {
      s_frame++;
      return;
   }

   if (qtmesh_rip_armed_flag)
   {
      flush_gte_records();
      if (s_iface.on_frame_end)
         s_iface.on_frame_end(s_iface.ctx, s_frame);
   }

   s_frame++;
}

void qtmesh_rip_reset(void)
{
   s_frame = 0;
   s_gte_flushed = s_gte_seq;
   clear_pending();
}

#endif /* HAVE_QTMESH_RIP */
