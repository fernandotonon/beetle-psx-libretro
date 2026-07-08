#ifndef _PGXP_TYPES_H_
#define _PGXP_TYPES_H_

#include <stdint.h>

typedef struct PGXP_value_Tag
{
   float       x;
   float       y;
   float       z;
   union
   {
      uint32_t flags;
      uint8_t  compFlags[4];
      uint16_t halfFlags[2];
   };
   uint32_t    count;
   uint32_t    value;

   uint16_t    gFlags;
   uint8_t     lFlags;
   uint8_t     hFlags;

   /* QtMesh rip provenance tag (issue #814). 0 = untagged; otherwise the
    * GTE record ring index + 1 of the RTPS/RTPT transform that produced
    * this value. Copied on pure struct moves; any operation that recomputes
    * or splices shadow components must reset it to 0 (see PGXP_RIP_TAG_DROP
    * call sites). Present unconditionally so the struct layout does not
    * depend on HAVE_QTMESH_RIP; zero-init (memset) naturally means
    * "untagged". */
   uint32_t    rip_tag;
} PGXP_value;

/* Drop the rip provenance tag on value mutation. Kept as a macro so the
 * ~30 call sites in pgxp_cpu.c / pgxp_mem.c read as annotations. */
#define PGXP_RIP_TAG_DROP(pV) ((pV)->rip_tag = 0)

#endif/*_PGXP_TYPES_H_*/
