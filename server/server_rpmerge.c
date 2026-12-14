/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 MaliBridge contributors
 *
 * rp_merge: a dynamic rendering that SUSPENDS and is RESUMED straight away in the same command buffer
 * (vkCmdEndRendering immediately followed by a resuming vkCmdBeginRendering) is one render pass instance
 * by the Vulkan specification's own rules: this hands it to every layer and to the driver as one.
 *
 * Why: vkd3d-proton 3.x turns "tiler_suspend_resume" on for Arm, Qualcomm, PowerVR and the Mesa tilers
 * (libs/vkd3d/device_workarounds.c). Every D3D12 render pass is then begun SUSPENDING, in case the command
 * list ends inside it; when something else has to be recorded first (a barrier, a copy, a clear) it is ended
 * and an empty RESUMING part is recorded right after it, which closes the instance (command.c,
 * d3d12_command_list_end_rendering: "BeginRendering(RESUMING) EndRendering"). On a driver that follows the
 * chain that costs nothing; beneath pv_suspend (server_pvsusp.c), which begins every part as a whole pass,
 * it is two passes where the app made one, the second empty and loading and storing every attachment, and
 * the first storing every attachment with its resolves moved to the second. Diablo IV (Steam 2344520, DX12,
 * Mali-G925 r49p1, MaliBridge 0.5.7): ~1,500 passes a frame, 99% of them pv_suspend parts, at 2.0 parts a
 * chain - most of them these pairs.
 *
 * The merge, at the command stream (above every layer, so each sees one pass): when a vkCmdBeginRendering
 * that suspends is replayed, the stream is read ahead to its vkCmdEndRendering. If the very next command is a
 * vkCmdBeginRendering that resumes the same rendering (same render area, layers, view mask, attachments,
 * layouts, flags other than the two), the end and that begin are left out and the instance continues: it
 * begins with the first part's load ops and takes the last part's store ops, resolves and SUSPENDING bit.
 * Repeated while the merged part still suspends. A chain that crosses command buffers is left as it is.
 * Nothing in between (no command at all, not even state) is the only case taken: that is vkd3d-proton's
 * pattern, and it leaves nothing to reason about. A pNext on one side and not the other: not merged.
 * VKBRIDGE_RP_MERGE=0: off. Our own code from the Vulkan specification (Render Pass suspension).
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <stdlib.h>
#include <string.h>

#define MAXC 16
#define MAXSKIP 128

static int rpm_off[VKB_MAX_TABLES];
static uint64_t n_merged, n_streams;

/* the stream offsets (entry headers) the merge left out, ascending: the replay loop skips them */
static __thread size_t skip_at[MAXSKIP];
static __thread uint32_t nskip, iskip;

void vkb_rpmerge_stream_begin(void) { nskip = iskip = 0; }

int vkb_rpmerge_skip(size_t hdr)
{
    if (iskip >= nskip || skip_at[iskip] != hdr) return 0;
    iskip++;
    return 1;
}

typedef struct part {
    VkRenderingInfo info;
    VkRenderingAttachmentInfo col[MAXC], dep, sten;
} part;

/* decodes one vkCmdBeginRendering entry's arguments (the generated vkb_sv_vkCmdBeginRendering's order) */
static int decode_begin(vkb_arena *arena, const uint8_t *p, uint32_t n, part *out)
{
    vkb_dec d;
    vkb_dec_init(&d, p, n, arena, NULL, 0);
    (void)vkb_dec_u64(&d); /* the command buffer */
    if (!vkb_dec_u8(&d) || vkb_dec_u32(&d) != 1 || d.err) return 0;
    VkRenderingInfo *ri = vkb_dec_alloc(&d, sizeof(*ri));
    if (!ri) return 0;
    vkb_dec_VkRenderingInfo(&d, ri);
    if (d.err || ri->colorAttachmentCount > MAXC) return 0;
    out->info = *ri;
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) out->col[i] = ri->pColorAttachments[i];
    out->info.pColorAttachments = ri->colorAttachmentCount ? out->col : NULL;
    if (ri->pDepthAttachment) out->dep = *ri->pDepthAttachment, out->info.pDepthAttachment = &out->dep;
    if (ri->pStencilAttachment) out->sten = *ri->pStencilAttachment, out->info.pStencilAttachment = &out->sten;
    return 1;
}

static int same_att(const VkRenderingAttachmentInfo *a, const VkRenderingAttachmentInfo *b)
{
    if (!a || !b) return a == b;
    return a->imageView == b->imageView && a->imageLayout == b->imageLayout && !a->pNext == !b->pNext;
}

static int resumes(const part *a, const part *b)
{
    const VkRenderingFlags sr = VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT;
    const VkRenderingInfo *x = &a->info, *y = &b->info;
    if (!(y->flags & VK_RENDERING_RESUMING_BIT) || (x->flags & ~sr) != (y->flags & ~sr)) return 0;
    if (!x->pNext != !y->pNext || x->layerCount != y->layerCount || x->viewMask != y->viewMask) return 0;
    if (memcmp(&x->renderArea, &y->renderArea, sizeof(x->renderArea)) || x->colorAttachmentCount != y->colorAttachmentCount) return 0;
    for (uint32_t i = 0; i < x->colorAttachmentCount; i++)
        if (!same_att(&x->pColorAttachments[i], &y->pColorAttachments[i])) return 0;
    return same_att(x->pDepthAttachment, y->pDepthAttachment) && same_att(x->pStencilAttachment, y->pStencilAttachment);
}

/* the merged instance ends as the later part does */
static void take_end(VkRenderingAttachmentInfo *to, const VkRenderingAttachmentInfo *from)
{
    to->storeOp = from->storeOp;
    to->resolveMode = from->resolveMode;
    to->resolveImageView = from->resolveImageView;
    to->resolveImageLayout = from->resolveImageLayout;
}

static void count(uint32_t k)
{
    uint64_t m = __atomic_add_fetch(&n_merged, k, __ATOMIC_RELAXED);
    __atomic_add_fetch(&n_streams, 1, __ATOMIC_RELAXED);
    if (m == k)
        VKB_INFO("rp_merge: a suspended dynamic rendering resumed straight away in the same command buffer went on as one "
                 "render pass instance (vkd3d-proton's tiler suspend/resume pairs; VKBRIDGE_RP_MERGE=0 turns this off)");
}

#define ALIGN8(x) (((size_t)(x) + 7) & ~(size_t)7)

/* At a stream's vkCmdBeginRendering (entry body s+pos, n bytes): 1 when merged and begun here, 0 for the normal path. */
int vkb_rpmerge_begin(vkb_srv_call *c, const uint8_t *s, size_t len, size_t pos, uint32_t n)
{
    if (!c->table || c->table->id >= VKB_MAX_TABLES || rpm_off[c->table->id] || !c->dt->vkCmdBeginRendering) return 0;
    part a;
    if (n < 8 || !decode_begin(c->d.arena, s + pos, n, &a) || !(a.info.flags & VK_RENDERING_SUSPENDING_BIT)) return 0;
    uint64_t cbv;
    memcpy(&cbv, s + pos, 8);
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)cbv;
    uint32_t merged = 0;
    size_t q = pos + ALIGN8(n);
    while ((a.info.flags & VK_RENDERING_SUSPENDING_BIT) && nskip + 2 <= MAXSKIP) {
        /* read ahead to this part's end: its first vkCmdEndRendering (a begin before it: not a stream to touch) */
        size_t end = 0;
        while (q + 8 <= len) {
            uint32_t id, m;
            memcpy(&id, s + q, 4);
            memcpy(&m, s + q + 4, 4);
            if (m > len - q - 8) break; /* a bad entry: the replay says so when it gets there */
            if (id == VKB_CMD_vkCmdEndRendering) {
                end = q;
                break;
            }
            if (id == VKB_CMD_vkCmdBeginRendering || id == VKB_CMD_vkCmdBeginRenderPass || id == VKB_CMD_vkCmdBeginRenderPass2 ||
                id == VKB_CMD_vkCmdEndRendering2KHR)
                break;
            q += 8 + ALIGN8(m);
        }
        if (!end) break;
        uint32_t em, bid, bm;
        memcpy(&em, s + end + 4, 4);
        size_t nb = end + 8 + ALIGN8(em);
        if (nb + 8 > len) break;
        memcpy(&bid, s + nb, 4);
        memcpy(&bm, s + nb + 4, 4);
        if (bid != VKB_CMD_vkCmdBeginRendering || bm > len - nb - 8) break;
        part b;
        if (!decode_begin(c->d.arena, s + nb + 8, bm, &b) || !resumes(&a, &b)) break;
        /* one instance: the first part's begin, the later part's end */
        for (uint32_t i = 0; i < a.info.colorAttachmentCount; i++) take_end(&a.col[i], &b.col[i]);
        if (a.info.pDepthAttachment) take_end(&a.dep, &b.dep);
        if (a.info.pStencilAttachment) take_end(&a.sten, &b.sten);
        a.info.flags = (a.info.flags & ~VK_RENDERING_SUSPENDING_BIT) | (b.info.flags & VK_RENDERING_SUSPENDING_BIT);
        skip_at[nskip++] = end;
        skip_at[nskip++] = nb;
        merged++;
        q = nb + 8 + ALIGN8(bm);
    }
    if (!merged) return 0;
    count(merged);
    c->dt->vkCmdBeginRendering(cb, &a.info);
    return 1;
}

void vkb_rpmerge_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    const char *v = vkb_srv_env("VKBRIDGE_RP_MERGE");
    rpm_off[t->id] = v && *v && !strcmp(v, "0");
}

void vkb_rpmerge_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || rpm_off[t->id]) return;
    uint64_t m = __atomic_load_n(&n_merged, __ATOMIC_RELAXED);
    if (m)
        VKB_INFO("rp_merge: device %u gone; %llu suspend/resume pair(s) merged so far, in %llu render pass instance(s)", t->id,
                 (unsigned long long)m, (unsigned long long)__atomic_load_n(&n_streams, __ATOMIC_RELAXED));
}
