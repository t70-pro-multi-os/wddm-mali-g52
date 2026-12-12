# The MT6789 backend's H.264 parameter sets (video/mtk/h264_ps.c) on the
# host, against the H.264 streams in tests/data. `make run`; `make
# ffmpeg-check` also decodes each stream and its rebuilt copy with FFmpeg;
# `make plans` writes what vcuhost --decode sends.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

D = ../data
P = ../../tools/windows/vdectest
STREAMS = $(wildcard $(D)/*.264)

M = ../../video/mtk

mtkvdec-host: test.c $(M)/h264_ps.c $(M)/h264_ps.h $(M)/mtk_vdec.c $(M)/mtk_vdec.h $(M)/mtk_vdec_kmd.h \
	      ../../video/vdec_kmd.h $(P)/h264parse.c $(P)/h264parse.h
	$(CC) $(CFLAGS) -o $@ test.c $(M)/h264_ps.c $(M)/mtk_vdec.c $(P)/h264parse.c

run: mtkvdec-host
	@set -e; ./mtkvdec-host; for s in $(STREAMS); do ./mtkvdec-host $$s; ./mtkvdec-host $$s --perturb; done

# Every picture FFmpeg decodes from the rebuilt stream is one it decodes
# from the original: the same frames, compared as sorted MD5s because the
# rebuilt sets ask for no reordering (DXVA keeps the display order).
ffmpeg-check: mtkvdec-host
	@set -e; for s in $(STREAMS); do \
	  ./mtkvdec-host $$s --out rebuilt.264 >/dev/null; \
	  ffmpeg -v error -i $$s -f framemd5 - | grep -v '^#' | awk -F, '{print $$NF}' | sort > a.md5; \
	  ffmpeg -v error -i rebuilt.264 -f framemd5 - | grep -v '^#' | awk -F, '{print $$NF}' | sort > b.md5; \
	  test -s a.md5; cmp a.md5 b.md5; echo "$$s: $$(wc -l < a.md5) frames, the same from the rebuilt sets"; \
	done; rm -f rebuilt.264 a.md5 b.md5

# What the backend sends the decoder for each stream (--plan), for
# vcuhost --decode on the made-up daemon (vcodec/tests/fakevpud/check.py
# --plans). PLANS: the directory.
PLANS ?= plans
plans: mtkvdec-host
	@set -e; mkdir -p $(PLANS); for s in $(STREAMS); do \
	  ./mtkvdec-host $$s --plan $(PLANS)/$$(basename $$s .264).plan >/dev/null; done

clean:
	rm -f mtkvdec-host rebuilt.264 a.md5 b.md5 plans/*.plan
