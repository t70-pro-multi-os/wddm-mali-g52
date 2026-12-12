# The MT6789 backend's H.264 parameter sets (video/mtk/h264_ps.c) and HEVC
# parameter sets and slice headers (video/mtk/hevc_ps.c) on the host,
# against the H.264 and HEVC streams in tests/data. `make run`; `make
# ffmpeg-check` also decodes each stream and its rebuilt copy with FFmpeg;
# `make plans` writes what vcuhost --decode sends.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

D = ../data
P = ../../tools/windows/vdectest
H264 = $(wildcard $(D)/*.264)
HEVC = $(wildcard $(D)/*.hevc)
STREAMS = $(H264) $(HEVC)

M = ../../video/mtk
SRC = test.c hevc.c $(M)/h264_ps.c $(M)/hevc_ps.c $(M)/mtk_vdec.c $(P)/h264parse.c $(P)/hevcparse.c

mtkvdec-host: $(SRC) common.h $(M)/h264_ps.h $(M)/hevc_ps.h $(M)/mtk_vdec.h $(M)/mtk_vdec_frames.h \
	      $(M)/mtk_vdec_kmd.h ../../video/vdec_kmd.h $(P)/h264parse.h $(P)/hevcparse.h
	$(CC) $(CFLAGS) -o $@ $(SRC)

run: mtkvdec-host
	@set -e; ./mtkvdec-host; for s in $(STREAMS); do ./mtkvdec-host $$s; ./mtkvdec-host $$s --perturb; done

# Every picture FFmpeg decodes from the rebuilt stream is one it decodes
# from the original: the same frames, compared as sorted MD5s because the
# rebuilt sets ask for no reordering (DXVA keeps the display order).
ffmpeg-check: mtkvdec-host
	@set -e; for s in $(STREAMS); do \
	  r=rebuilt.$${s##*.}; ./mtkvdec-host $$s --out $$r >/dev/null; \
	  ffmpeg -v error -i $$s -f framemd5 - | grep -v '^#' | awk -F, '{print $$NF}' | sort > a.md5; \
	  ffmpeg -v error -i $$r -f framemd5 - | grep -v '^#' | awk -F, '{print $$NF}' | sort > b.md5; \
	  test -s a.md5; cmp a.md5 b.md5; echo "$$s: $$(wc -l < a.md5) frames, the same from the rebuilt stream"; \
	done; rm -f rebuilt.264 rebuilt.hevc a.md5 b.md5

# What the backend sends the decoder for each stream (--plan), for
# vcuhost --decode on the made-up daemon (vcodec/tests/fakevpud/check.py
# --plans): NAME.plan for H.264, NAME.hevc.plan for HEVC. PLANS: the
# directory.
PLANS ?= plans
plans: mtkvdec-host
	@set -e; mkdir -p $(PLANS); for s in $(H264); do \
	  ./mtkvdec-host $$s --plan $(PLANS)/$$(basename $$s .264).plan >/dev/null; done; \
	for s in $(HEVC); do \
	  ./mtkvdec-host $$s --plan $(PLANS)/$$(basename $$s .hevc).hevc.plan >/dev/null; done

clean:
	rm -f mtkvdec-host rebuilt.264 rebuilt.hevc a.md5 b.md5 plans/*.plan
