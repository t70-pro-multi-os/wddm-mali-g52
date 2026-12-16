# The MT6789 backend's H.264 parameter sets (video/mtk/h264_ps.c), HEVC
# parameter sets and slice headers (video/mtk/hevc_ps.c) and VP9 frame
# check (video/mtk/vp9_frame.c) on the host, against the H.264, HEVC and
# VP9 streams in tests/data. `make run`; `make ffmpeg-check` also decodes
# each stream and its rebuilt copy with FFmpeg; `make plans` writes what
# vcuhost --decode sends.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

D = ../data
P = ../../tools/windows/vdectest
H264 = $(wildcard $(D)/*.264)
HEVC = $(wildcard $(D)/*.hevc)
VP9 = $(filter-out %.av1.ivf,$(wildcard $(D)/*.ivf))
STREAMS = $(H264) $(HEVC) $(VP9)

M = ../../video/mtk
MTK_ASSEMBLY = $(M)/h264_ps.c $(M)/hevc_ps.c $(M)/vp9_frame.c $(M)/mtk_vdec.c
MTK_HEADERS = $(M)/h264_ps.h $(M)/hevc_ps.h $(M)/vp9_frame.h $(M)/mtk_vdec.h \
              $(M)/mtk_vdec_frames.h $(M)/mtk_vdec_kmd.h
SRC = test.c hevc.c vp9.c $(MTK_ASSEMBLY) $(P)/h264parse.c $(P)/hevcparse.c $(P)/vp9parse.c

mtkvdec-host: $(SRC) common.h $(M)/h264_ps.h $(M)/hevc_ps.h $(M)/vp9_frame.h $(M)/mtk_vdec.h \
	      $(M)/mtk_vdec_frames.h $(M)/mtk_vdec_kmd.h ../../video/vdec_kmd.h $(P)/h264parse.h \
	      $(P)/hevcparse.h $(P)/vp9parse.h
	$(CC) $(CFLAGS) -o $@ $(SRC)

output-host: output.c $(M)/mtk_vdec_output.c $(M)/mtk_vdec_output.h $(M)/mtk_vdec_kmd.h
	$(CC) $(CFLAGS) -o $@ output.c $(M)/mtk_vdec_output.c

CLIENT_SRC = client.c $(MTK_ASSEMBLY) $(M)/mtk_vdec_client.c $(M)/mtk_vdec_output.c
client-host: $(CLIENT_SRC) $(MTK_HEADERS) $(M)/mtk_vdec_client.h $(M)/mtk_vdec_output.h ../../video/vdec.h
	$(CC) $(CFLAGS) -o $@ $(CLIENT_SRC)

run: mtkvdec-host portable-queue output-host client-host
	./output-host
	./client-host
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
	done; rm -f rebuilt.264 rebuilt.hevc rebuilt.ivf a.md5 b.md5

# What the backend sends the decoder for each stream (--plan), for
# vcuhost --decode on the made-up daemon (vcodec/tests/fakevpud/check.py
# --plans): NAME.plan for H.264, NAME.hevc.plan for HEVC, NAME.vp9.plan
# for VP9. PLANS: the directory.
PLANS ?= plans
plans: mtkvdec-host
	@set -e; mkdir -p $(PLANS); for s in $(H264); do \
	  ./mtkvdec-host $$s --plan $(PLANS)/$$(basename $$s .264).plan >/dev/null; done; \
	for s in $(HEVC); do \
	  ./mtkvdec-host $$s --plan $(PLANS)/$$(basename $$s .hevc).hevc.plan >/dev/null; done; \
	for s in $(VP9); do \
	  ./mtkvdec-host $$s --plan $(PLANS)/$$(basename $$s .ivf).vp9.plan >/dev/null; done

clean:
	rm -f mtkvdec-host queue-escape-host output-host client-host rebuilt.264 rebuilt.hevc rebuilt.ivf a.md5 b.md5 plans/*.plan

# Exercise the production VSI queue and escape ABI in the host suite.
PORTABLE_BIN ?= queue-escape-host
PORTABLE_SRC = queue_escape.c ../../drivers/mtkvcu/vdec_core.c ../../drivers/mtkvcu/vcu_core.c
PORTABLE_HEADERS = ../../drivers/mtkvcu/vdec_core.h ../../drivers/mtkvcu/vcu_core.h \
                   ../../vcodec/include/vcu_uapi.h ../../video/vdec_kmd.h \
                   ../../video/mtk/mtk_vdec_kmd.h

.PHONY: portable-queue
$(PORTABLE_BIN): $(PORTABLE_SRC) $(PORTABLE_HEADERS)
	$(CC) $(CFLAGS) -I../../vcodec/include -o $@ $(PORTABLE_SRC)

portable-queue: $(PORTABLE_BIN)
	"$(abspath $(PORTABLE_BIN))"
