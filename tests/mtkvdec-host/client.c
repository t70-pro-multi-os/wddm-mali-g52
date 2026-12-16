// SPDX-License-Identifier: GPL-2.0
/*
 * Exercise the MT6789 VDEC UMD client through its actual OPEN/SUBMIT/RESET/COPY
 * protocol. The fake transport models the status and display metadata returned
 * by mtkvcu; all frame memory is a small deterministic NV12 buffer.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../video/mtk/mtk_vdec_client.h"
#include "../../video/mtk/mtk_vdec_kmd.h"

static unsigned checks, failures;

#define CHECK(expr) do { \
	++checks; \
	if (!(expr)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
		++failures; \
	} \
} while (0)

#define CALLS_MAX 16u
#define STEPS_MAX 8u
#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

struct submit_step {
	unsigned frame;
	int zero_input;
	unsigned replay;
	unsigned changed;
	uint64_t held;
	unsigned next_frame;
	MTK_VDEC_LAYOUT layout;
	MTK_VDEC_LAYOUT next_layout;
};

struct fake {
	vdec_codec codec;
	unsigned width, height;
	MTK_VDEC_LAYOUT initial_layout;
	MTK_VDEC_LAYOUT drain_layout;
	struct submit_step steps[STEPS_MAX];
	unsigned step_count, step_at;
	const uint8_t *expected_data;
	unsigned expected_bytes;
	unsigned calls[CALLS_MAX], call_count;
	unsigned opens, submits, resets, copies;
	unsigned header_seen;
	unsigned copy_frame;
	MTK_VDEC_LAYOUT copy_layout;
	int mismatch_copy_layout;
};

static MTK_VDEC_LAYOUT nv12_layout(unsigned width, unsigned height)
{
	MTK_VDEC_LAYOUT layout;

	memset(&layout, 0, sizeof(layout));
	layout.Width = width;
	layout.Height = height;
	layout.BufferWidth = width;
	layout.BufferHeight = height;
	layout.PlaneBytes[0] = width * height;
	layout.PlaneBytes[1] = width * (height / 2);
	layout.CropWidth = width;
	layout.CropHeight = height;
	layout.Fourcc = FOURCC('N', 'V', '1', '2');
	layout.BitDepth = 8;
	layout.Dpb = 4;
	return layout;
}

static void fake_init(struct fake *f, vdec_codec codec)
{
	memset(f, 0, sizeof(*f));
	f->codec = codec;
	f->width = 16;
	f->height = 8;
	f->initial_layout = nv12_layout(4, 2);
}

static void add_step(struct fake *f, unsigned frame, int zero_input, uint64_t held, unsigned next_frame,
		     unsigned changed, unsigned replay, const MTK_VDEC_LAYOUT *layout,
		     const MTK_VDEC_LAYOUT *next_layout)
{
	struct submit_step *step;

	CHECK(f->step_count < STEPS_MAX);
	if (f->step_count >= STEPS_MAX)
		return;
	step = &f->steps[f->step_count++];
	memset(step, 0, sizeof(*step));
	step->frame = frame;
	step->zero_input = zero_input;
	step->held = held;
	step->next_frame = next_frame;
	step->changed = changed;
	step->replay = replay;
	step->layout = *layout;
	if (next_layout)
		step->next_layout = *next_layout;
}

static void return_status(void *out, const MTK_VDEC_STATUS_OUT *status)
{
	memcpy(out, status, sizeof(*status));
}

static int fake_call(void *ctx, unsigned code, const void *input, unsigned in_size, void *output,
		     unsigned out_size)
{
	struct fake *f = ctx;
	unsigned want_in = 0, want_out = 0;

	if (f->call_count < CALLS_MAX)
		f->calls[f->call_count++] = code;
	else
		CHECK(0);
	CHECK(mtk_vdec_kmd_sizes(code, &want_in, &want_out));
	CHECK(in_size == want_in && out_size == want_out);
	if (in_size && !input)
		return -1;
	if (out_size && !output)
		return -1;

	if (code == IOCTL_MTK_VDEC_OPEN) {
		const MTK_VDEC_OPEN_IN *open = input;
		unsigned codec = f->codec == VDEC_CODEC_H264 ? MTK_VDEC_CODEC_H264 : MTK_VDEC_CODEC_HEVC;

		CHECK(!f->opens++);
		CHECK(open->Codec == codec && open->Planes == 2);
		CHECK(open->Width == f->width && open->Height == f->height);
		CHECK(!open->reserved[0] && !open->reserved[1] && !open->reserved[2] && !open->reserved[3]);
		CHECK(!output && !out_size);
		return 0;
	}

	if (code == IOCTL_MTK_VDEC_SUBMIT) {
		const MTK_VDEC_SUBMIT_IN *submit = input;
		MTK_VDEC_STATUS_OUT status;

		memset(&status, 0, sizeof(status));
		status.NextFrame = MTK_VDEC_NO_FRAME;
		if (!f->header_seen) {
			CHECK(submit->Frame == MTK_VDEC_NO_FRAME);
			CHECK(submit->Data == (unsigned long long)(uintptr_t)f->expected_data);
			CHECK(submit->Bytes == f->expected_bytes);
			CHECK(!submit->Reserved[0] && !submit->Reserved[1]);
			status.Changed = MTK_VDEC_RES_CHANGE;
			status.ReplayInput = 1;
			status.Layout = f->initial_layout;
			f->header_seen = 1;
		} else {
			const struct submit_step *step;

			CHECK(f->step_at < f->step_count);
			if (f->step_at >= f->step_count)
				return -1;
			step = &f->steps[f->step_at++];
			CHECK(submit->Frame == step->frame);
			if (step->zero_input) {
				CHECK(!submit->Data && !submit->Bytes);
			} else {
				CHECK(submit->Data == (unsigned long long)(uintptr_t)f->expected_data);
				CHECK(submit->Bytes == f->expected_bytes);
			}
			CHECK(!submit->Reserved[0] && !submit->Reserved[1]);
			status.Held = step->held;
			status.NextFrame = step->next_frame;
			status.Changed = step->changed;
			status.ReplayInput = step->replay;
			status.Layout = step->layout;
			status.NextLayout = step->next_layout;
			if (step->next_frame != MTK_VDEC_NO_FRAME) {
				f->copy_frame = step->next_frame;
				f->copy_layout = step->next_layout;
			}
		}
		f->submits++;
		return_status(output, &status);
		return 0;
	}

	if (code == IOCTL_MTK_VDEC_RESET) {
		const MTK_VDEC_RESET_IN *reset = input;
		MTK_VDEC_STATUS_OUT status;

		CHECK(reset->Mode == MTK_VDEC_DRAIN && !reset->Reserved);
		memset(&status, 0, sizeof(status));
		status.NextFrame = MTK_VDEC_NO_FRAME;
		status.Changed = MTK_VDEC_RES_CHANGE;
		status.ReplayInput = 1;
		status.Layout = f->drain_layout;
		f->resets++;
		return_status(output, &status);
		return 0;
	}

	if (code == IOCTL_MTK_VDEC_COPY) {
		const MTK_VDEC_COPY_IN *copy = input;
		MTK_VDEC_COPY_OUT reply;
		uint8_t *y, *uv;

		CHECK(copy->Frame == f->copy_frame && !copy->Reserved);
		CHECK(copy->Plane[0] && copy->Plane[1]);
		CHECK(copy->Capacity[0] == f->copy_layout.PlaneBytes[0]);
		CHECK(copy->Capacity[1] == f->copy_layout.PlaneBytes[1]);
		if (!copy->Plane[0] || !copy->Plane[1] ||
		    copy->Capacity[0] < f->copy_layout.PlaneBytes[0] ||
		    copy->Capacity[1] < f->copy_layout.PlaneBytes[1])
			return -1;
		y = (uint8_t *)(uintptr_t)copy->Plane[0];
		uv = (uint8_t *)(uintptr_t)copy->Plane[1];
		for (unsigned i = 0; i < f->copy_layout.PlaneBytes[0]; ++i)
			y[i] = (uint8_t)(0x20 + i);
		for (unsigned i = 0; i < f->copy_layout.PlaneBytes[1]; ++i)
			uv[i] = (uint8_t)(0xa0 + i);
		memset(&reply, 0, sizeof(reply));
		reply.Timestamp = 0x12345678ull;
		reply.Layout = f->copy_layout;
		if (f->mismatch_copy_layout)
			reply.Layout.CropWidth++;
		memcpy(output, &reply, sizeof(reply));
		f->copies++;
		return 0;
	}

	CHECK(0);
	return -1;
}

static MtkVdecClient *create(struct fake *f, char *err, size_t errlen)
{
	return mtk_vdec_client_create(f->codec, f->width, f->height, fake_call, f, err, errlen);
}

static void set_input(struct fake *f, const uint8_t *data, size_t len)
{
	f->expected_data = data;
	f->expected_bytes = (unsigned)len;
}

static void check_picture(const vdec_picture *picture, const MTK_VDEC_LAYOUT *layout)
{
	CHECK(!picture->in_target && picture->data);
	CHECK(picture->width == layout->Width && picture->height == layout->Height);
	CHECK(picture->stride == layout->Width && picture->luma_rows == layout->Height);
	if (!picture->data)
		return;
	for (unsigned i = 0; i < layout->PlaneBytes[0]; ++i)
		CHECK(picture->data[i] == (uint8_t)(0x20 + i));
	for (unsigned i = 0; i < layout->PlaneBytes[1]; ++i)
		CHECK(picture->data[layout->PlaneBytes[0] + i] == (uint8_t)(0xa0 + i));
}

static void check_calls(const struct fake *f, const unsigned *expected, unsigned count)
{
	CHECK(f->call_count == count);
	for (unsigned i = 0; i < f->call_count && i < count; ++i)
		CHECK(f->calls[i] == expected[i]);
}

static void test_header_replay_copy(void)
{
	static const unsigned calls[] = {
		IOCTL_MTK_VDEC_OPEN, IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_COPY,
	};
	const uint8_t bytes[] = { 0, 0, 1, 0x65, 0x11, 0x22 };
	struct fake f;
	MtkVdecAu au = { .surface = 3, .refs = 0, .len = sizeof(bytes), .sets = 0 };
	MTK_VDEC_LAYOUT layout = nv12_layout(4, 2);
	vdec_picture picture = {0};
	char err[128] = {0};
	MtkVdecClient *client;

	fake_init(&f, VDEC_CODEC_H264);
	set_input(&f, bytes, sizeof(bytes));
	add_step(&f, au.surface, 1, 1ull << au.surface, au.surface, 0, 0, &layout, &layout);
	client = create(&f, err, sizeof(err));
	CHECK(client != NULL);
	if (!client)
		return;
	CHECK(mtk_vdec_client_submit(client, &au, bytes, &picture, err, sizeof(err)) == 0);
	check_picture(&picture, &layout);
	CHECK(f.opens == 1 && f.submits == 2 && f.copies == 1 && f.resets == 0);
	check_calls(&f, calls, sizeof(calls) / sizeof(calls[0]));
	mtk_vdec_client_destroy(client);
}

static void test_hevc_refs_and_spare(void)
{
	static const unsigned calls[] = {
		IOCTL_MTK_VDEC_OPEN, IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_COPY,
		IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_COPY, IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_COPY,
	};
	const uint8_t bytes0[] = { 0x26, 0x01, 0x10 };
	const uint8_t bytes1[] = { 0x26, 0x01, 0x20 };
	const uint8_t bytes2[] = { 0x26, 0x01, 0x30 };
	struct fake f;
	MtkVdecAu au = { .surface = 5, .len = sizeof(bytes0) };
	MTK_VDEC_LAYOUT layout = nv12_layout(4, 2);
	vdec_picture picture = {0};
	char err[128] = {0};
	MtkVdecClient *client;

	fake_init(&f, VDEC_CODEC_HEVC);
	set_input(&f, bytes0, sizeof(bytes0));
	add_step(&f, 5, 1, 1ull << 5, 5, 0, 0, &layout, &layout);
	add_step(&f, 32, 0, (1ull << 5) | (1ull << 32), 32, 0, 0, &layout, &layout);
	add_step(&f, 6, 0, (1ull << 32) | (1ull << 6), 6, 0, 0, &layout, &layout);
	client = create(&f, err, sizeof(err));
	CHECK(client != NULL);
	if (!client)
		return;
	CHECK(mtk_vdec_client_submit(client, &au, bytes0, &picture, err, sizeof(err)) == 0);
	check_picture(&picture, &layout);

	au.refs = 1u << 5;
	au.len = sizeof(bytes1);
	set_input(&f, bytes1, sizeof(bytes1));
	CHECK(mtk_vdec_client_submit(client, &au, bytes1, &picture, err, sizeof(err)) == 0);
	check_picture(&picture, &layout);

	au.surface = 6;
	au.refs = 1u << 5; /* Surface 5 now maps to held spare frame 32. */
	au.len = sizeof(bytes2);
	set_input(&f, bytes2, sizeof(bytes2));
	CHECK(mtk_vdec_client_submit(client, &au, bytes2, &picture, err, sizeof(err)) == 0);
	check_picture(&picture, &layout);
	CHECK(f.opens == 1 && f.submits == 4 && f.copies == 3 && f.resets == 0);
	CHECK(f.steps[1].frame == 32);
	check_calls(&f, calls, sizeof(calls) / sizeof(calls[0]));
	mtk_vdec_client_destroy(client);
}

static void test_resolution_drain_replay(void)
{
	static const unsigned calls[] = {
		IOCTL_MTK_VDEC_OPEN, IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_COPY,
		IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_RESET, IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_COPY,
	};
	const uint8_t bytes0[] = { 0, 0, 1, 0x65, 0x41 };
	const uint8_t bytes1[] = { 0, 0, 1, 0x65, 0x42 };
	struct fake f;
	MtkVdecAu au = { .surface = 1, .len = sizeof(bytes0) };
	MTK_VDEC_LAYOUT old_layout = nv12_layout(4, 2);
	MTK_VDEC_LAYOUT new_layout = nv12_layout(2, 4);
	vdec_picture picture = {0};
	char err[128] = {0};
	MtkVdecClient *client;

	fake_init(&f, VDEC_CODEC_H264);
	f.drain_layout = new_layout;
	set_input(&f, bytes0, sizeof(bytes0));
	add_step(&f, 1, 1, 1ull << 1, 1, 0, 0, &old_layout, &old_layout);
	add_step(&f, 2, 0, 1ull << 1, MTK_VDEC_NO_FRAME, MTK_VDEC_RES_CHANGE, 1,
		 &new_layout, &new_layout);
	add_step(&f, 2, 1, 1ull << 2, 2, 0, 0, &new_layout, &new_layout);
	client = create(&f, err, sizeof(err));
	CHECK(client != NULL);
	if (!client)
		return;
	CHECK(mtk_vdec_client_submit(client, &au, bytes0, &picture, err, sizeof(err)) == 0);
	check_picture(&picture, &old_layout);

	au.surface = 2;
	au.len = sizeof(bytes1);
	set_input(&f, bytes1, sizeof(bytes1));
	CHECK(mtk_vdec_client_submit(client, &au, bytes1, &picture, err, sizeof(err)) == 0);
	check_picture(&picture, &new_layout);
	CHECK(f.opens == 1 && f.submits == 4 && f.copies == 2 && f.resets == 1);
	CHECK(f.step_at == 3);
	check_calls(&f, calls, sizeof(calls) / sizeof(calls[0]));
	mtk_vdec_client_destroy(client);
}

static void test_uncompleted_display_fails_closed(void)
{
	static const unsigned calls[] = { IOCTL_MTK_VDEC_OPEN, IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_SUBMIT };
	const uint8_t bytes[] = { 0, 0, 1, 0x65, 0x51 };
	struct fake f;
	MtkVdecAu au = { .surface = 2, .len = sizeof(bytes) };
	MTK_VDEC_LAYOUT layout = nv12_layout(4, 2);
	vdec_picture picture = { .width = 0xfeedu };
	char err[128] = {0};
	MtkVdecClient *client;
	unsigned before;

	fake_init(&f, VDEC_CODEC_H264);
	set_input(&f, bytes, sizeof(bytes));
	add_step(&f, 2, 1, 0, MTK_VDEC_NO_FRAME, 0, 0, &layout, &layout);
	client = create(&f, err, sizeof(err));
	CHECK(client != NULL);
	if (!client)
		return;
	CHECK(mtk_vdec_client_submit(client, &au, bytes, &picture, err, sizeof(err)) == -1);
	CHECK(picture.width == 0xfeedu && f.copies == 0);
	before = f.call_count;
	CHECK(mtk_vdec_client_submit(client, &au, bytes, &picture, err, sizeof(err)) == -1);
	CHECK(f.call_count == before);
	check_calls(&f, calls, sizeof(calls) / sizeof(calls[0]));
	mtk_vdec_client_destroy(client);
}

static void test_mismatched_display_fails_closed(void)
{
	static const unsigned calls[] = {
		IOCTL_MTK_VDEC_OPEN, IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_SUBMIT, IOCTL_MTK_VDEC_COPY,
	};
	const uint8_t bytes[] = { 0, 0, 1, 0x65, 0x61 };
	struct fake f;
	MtkVdecAu au = { .surface = 4, .len = sizeof(bytes) };
	MTK_VDEC_LAYOUT layout = nv12_layout(4, 2);
	vdec_picture picture = { .width = 0xbeefu };
	char err[128] = {0};
	MtkVdecClient *client;
	unsigned before;

	fake_init(&f, VDEC_CODEC_H264);
	f.mismatch_copy_layout = 1;
	set_input(&f, bytes, sizeof(bytes));
	add_step(&f, 4, 1, 1ull << 4, 4, 0, 0, &layout, &layout);
	client = create(&f, err, sizeof(err));
	CHECK(client != NULL);
	if (!client)
		return;
	CHECK(mtk_vdec_client_submit(client, &au, bytes, &picture, err, sizeof(err)) == -1);
	CHECK(picture.width == 0xbeefu && f.copies == 1);
	before = f.call_count;
	CHECK(mtk_vdec_client_submit(client, &au, bytes, &picture, err, sizeof(err)) == -1);
	CHECK(f.call_count == before);
	check_calls(&f, calls, sizeof(calls) / sizeof(calls[0]));
	mtk_vdec_client_destroy(client);
}

int main(void)
{
	test_header_replay_copy();
	test_hevc_refs_and_spare();
	test_resolution_drain_replay();
	test_uncompleted_display_fails_closed();
	test_mismatched_display_fails_closed();
	if (failures) {
		fprintf(stderr, "mtkvdec client: %u of %u checks failed\n", failures, checks);
		return 1;
	}
	printf("mtkvdec client: %u checks passed\n", checks);
	return 0;
}
