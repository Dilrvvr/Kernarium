/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Private Virtio-GPU extensions of the Darwin host: the memory report, the
 * frame colour description and the fence timelines of Virgl contexts.
 *
 * Memory report. The host GPU gives a guest a fixed device-memory budget that
 * the guest's own memory accounting cannot see. This extension lets the host
 * tell the guest kernel how much of the budget is in use and which guest
 * processes hold it. It is negotiated with VIRTIO_GPU_F_UML_MEMORY_REPORT and
 * used by the guest kernel alone: Mesa and libdrm never see it.
 *
 * Colour description. Without it the host cannot know what colours a
 * committed frame holds, and it offers one sRGB EDID. VIRTIO_GPU_F_UML_COLOR
 * lets the host offer an EDID with wide-colour or HDR blocks, and lets the
 * guest kernel tell the host, with each atomic commit that changes it, the
 * description of the frames that follow: the connector's Colorspace property
 * and its HDR_OUTPUT_METADATA blob. The guest kernel creates those two
 * properties only when the feature is negotiated, so a guest never sees a
 * wide-colour or HDR capability the host did not offer. VIRTIO_GPU_F_UML_
 * SCANOUT_10BIT, valid only with the first, lets the primary plane scan out
 * the two 10-bit formats below. Mesa and libdrm never see either.
 *
 * Ordering rule. The description is part of the control queue's order: the
 * driver queues VIRTIO_GPU_CMD_UML_SET_SCANOUT_DESCRIPTION before the
 * SET_SCANOUT and RESOURCE_FLUSH of the commit that changes it, and the host
 * applies it to every flush that follows it on the queue, until the next
 * description. A device reset, and a new negotiation of the features, return
 * the host to the description of an sRGB SDR frame, so the driver sends one
 * with the first commit after a probe. A suspend does not change it: the
 * requests the host keeps across a suspend were made under it, and the driver
 * sends one again with the first commit after a resume all the same. The host
 * refuses a body it does not know, with VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER,
 * and keeps what it had.
 *
 * Fence timelines. Without VIRTIO_GPU_F_UML_VIRGL_CTX_FENCE every fence the
 * driver emits for a Virgl context is on the device's one timeline, and the
 * driver signals a fence together with every earlier one: the host answers
 * fences in the order it was given them, whatever context they belong to.
 * With it the driver keeps the fences of each Virgl context's command
 * submissions on a timeline of its own, and sends them as fences of ring 0
 * (VIRTIO_GPU_FLAG_INFO_RING_IDX with ring_idx 0), so that the host may answer
 * a fence of one context before an earlier fence of another. A context's own
 * fences are still answered in order; a fence without the flag stays on the
 * device's timeline, which the host still answers in order. A context that
 * names rings of its own (Venus) keeps them, and is not affected. Mesa and
 * libdrm never see the feature.
 *
 * Bits 20 to 23 are the last device-specific feature bits (24 to 40 belong to
 * the transports), and upstream's virtio_gpu.h uses 0 to 4. Commands 0x0f00
 * and 0x0f01, response 0x11f0 and formats 0x0f01 and 0x0f02 lie in no range
 * upstream's header uses: its commands are 0x0100, 0x0200 and 0x0300 plus a
 * few, its successes 0x1100 plus a few, and its formats 1 to 134.
 *
 * The device raises the memory event with the display event's mechanism
 * (events_read in the configuration space, cleared through events_clear) only
 * after a GET_MEMORY with the SUBSCRIBE flag, and a GET_MEMORY without the flag
 * ends the subscription. A reply is built from the host's counters when the
 * command runs; it never waits for the renderer.
 */
#ifndef VIRTGPU_UML_H
#define VIRTGPU_UML_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/virtio_gpu.h>
#else
#include <stdint.h>
typedef uint8_t __u8;
typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint64_t __le64;
struct virtio_gpu_ctrl_hdr {
	__le32 type;
	__le32 flags;
	__le64 fence_id;
	__le32 ctx_id;
	__u8 ring_idx;
	__u8 padding[3];
} __attribute__((packed));
#endif

#define VIRTIO_GPU_F_UML_MEMORY_REPORT 23
/* Frame descriptions, the Colorspace and HDR_OUTPUT_METADATA properties, and
 * the EDID's colour blocks. */
#define VIRTIO_GPU_F_UML_COLOR 22
/* Valid only with VIRTIO_GPU_F_UML_COLOR: the host scans out the two 10-bit
 * formats below. */
#define VIRTIO_GPU_F_UML_SCANOUT_10BIT 21
/* The fence timelines of Virgl contexts above. */
#define VIRTIO_GPU_F_UML_VIRGL_CTX_FENCE 20

/* events_read bit 1; VIRTIO_GPU_EVENT_DISPLAY is bit 0. */
#define VIRTIO_GPU_EVENT_UML_MEMORY (1 << 1)

#define VIRTIO_GPU_CMD_UML_GET_MEMORY 0x0f00
#define VIRTIO_GPU_RESP_OK_UML_MEMORY 0x11f0
/* Answered with VIRTIO_GPU_RESP_OK_NODATA. */
#define VIRTIO_GPU_CMD_UML_SET_SCANOUT_DESCRIPTION 0x0f01

/*
 * The two 10-bit scanout formats, in the guest's byte order: 32-bit words with
 * the red channel in bits 0 to 9, green in 10 to 19 and blue in 20 to 29, and
 * the top two bits the alpha channel or unused. They are DRM_FORMAT_ABGR2101010
 * and DRM_FORMAT_XBGR2101010. A format field of RESOURCE_CREATE_2D,
 * SET_SCANOUT_BLOB or RESOURCE_CREATE_3D carries them only when
 * VIRTIO_GPU_F_UML_SCANOUT_10BIT was negotiated.
 */
#define VIRTIO_GPU_UML_FORMAT_R10G10B10X2_UNORM 0x0f01
#define VIRTIO_GPU_UML_FORMAT_R10G10B10A2_UNORM 0x0f02

/* GET_MEMORY flags. */
/* Raise VIRTIO_GPU_EVENT_UML_MEMORY when the pool's state changes. */
#define VIRTIO_GPU_UML_MEMORY_SUBSCRIBE (1 << 0)
/*
 * A reclaimer in the guest (Android's lmkd) acts on the reports, so a host
 * that has its own reclaimer stands down while this is set. Set per query: a
 * query without it, and a new connection, clear it.
 */
#define VIRTIO_GPU_UML_MEMORY_GUEST_RECLAIMS (1 << 1)

/* Reply state bits. */
/* Graphics memory use is near the budget and has been for a while. */
#define VIRTIO_GPU_UML_STATE_PRESSURE (1 << 0)
/* An allocation was refused since the previous GET_MEMORY. */
#define VIRTIO_GPU_UML_STATE_REFUSED (1 << 1)

/* The most holders a reply lists. */
#define VIRTIO_GPU_UML_MAX_HOLDERS 16
/* TASK_COMM_LEN, including the terminating NUL. */
#define VIRTIO_GPU_UML_COMM_LEN 16

/*
 * The holders listed are the guest processes that hold at least min_bytes of
 * the device memory and have been idle (no command and no retired fence of
 * any of their contexts) for at least min_idle_ms, the largest first, at most
 * max_holders of them (and no more than fit the reply buffer the guest gave).
 */
struct virtio_gpu_uml_get_memory {
	struct virtio_gpu_ctrl_hdr hdr;
	__le32 flags;
	__le32 max_holders;
	__le32 min_idle_ms;
	__le32 padding;
	__le64 min_bytes;
};

struct virtio_gpu_uml_memory_holder {
	__le64 bytes;
	/* The guest process (thread group ID in the initial PID namespace). */
	__le32 pid;
	/* How many of its Virtio-GPU contexts there are. */
	__le32 contexts;
	/* Saturates at 0xffffffff. */
	__le32 idle_ms;
	/* The process's command name, NUL-terminated. */
	char comm[VIRTIO_GPU_UML_COMM_LEN];
	__le32 padding;
};

struct virtio_gpu_uml_memory {
	struct virtio_gpu_ctrl_hdr hdr; /* type VIRTIO_GPU_RESP_OK_UML_MEMORY */
	/* The budget B, and 0 when the host has none. */
	__le64 budget_bytes;
	/* What the host GPU holds against it, caches the drivers keep included. */
	__le64 used_bytes;
	/* What the guest's contexts hold of it. */
	__le64 context_bytes;
	/* Allocations refused since the display was made. */
	__le64 refusals;
	__le32 state;
	/* How many events the host has raised in this connection. */
	__le32 generation;
	__le32 holder_count;
	__le32 padding;
	struct virtio_gpu_uml_memory_holder holders[];
};

/*
 * SET_SCANOUT_DESCRIPTION: what the frames of one scanout hold from the next
 * flush on. The body is fixed, packed and little-endian; version 1 is 96 bytes
 * and the host refuses any other size or version.
 */
#define VIRTIO_GPU_UML_DESCRIPTION_VERSION 1

/* flags: metadata is the committed HDR_OUTPUT_METADATA blob; without it the
 * frames carry no metadata. */
#define VIRTIO_GPU_UML_DESCRIPTION_METADATA_PRESENT (1 << 0)

/* struct hdr_output_metadata (type 1) of include/uapi/drm/drm_mode.h. */
struct virtio_gpu_uml_hdr_metadata {
	/* hdr_output_metadata.metadata_type: 0, HDMI_STATIC_METADATA_TYPE1. */
	__le32 metadata_type;
	/* hdr_metadata_infoframe.eotf: 0 traditional gamma SDR, 1 traditional
	 * gamma HDR, 2 SMPTE ST 2084 (PQ), 3 hybrid log-gamma. */
	__u8 eotf;
	/* hdr_metadata_infoframe.metadata_type: 0, static metadata type 1. */
	__u8 static_metadata_type;
	/* The three primaries' x and y, then the white point's, in units of
	 * 0.00002; luminances in cd/m2 (the minimum in 0.0001 cd/m2). */
	__le16 display_primaries[3][2];
	__le16 white_point[2];
	__le16 max_display_mastering_luminance;
	__le16 min_display_mastering_luminance;
	__le16 max_cll;
	__le16 max_fall;
} __attribute__((packed));

struct virtio_gpu_uml_set_scanout_description {
	struct virtio_gpu_ctrl_hdr hdr;
	/* VIRTIO_GPU_UML_DESCRIPTION_VERSION. */
	__le32 version;
	__le32 scanout_id;
	/* The DRM_MODE_COLORIMETRY_* value committed in the connector's
	 * Colorspace property (0, Default, for none). */
	__le32 colorimetry;
	__le32 flags;
	/* Meaningful only with METADATA_PRESENT; zero otherwise. Metadata with
	 * eotf 0, and no metadata, both describe an SDR frame. */
	struct virtio_gpu_uml_hdr_metadata metadata;
	/* Zero. */
	__u8 reserved[26];
} __attribute__((packed));

#endif /* VIRTGPU_UML_H */
