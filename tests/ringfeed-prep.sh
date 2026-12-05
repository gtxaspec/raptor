#!/bin/sh
# ringfeed-prep.sh IN.mp4 OUTDIR -- frame the video (Annex B access units)
# and audio packets of an mp4 into OUTDIR/video.frm and OUTDIR/audio.frm
# for tests/ringfeed.
set -e
in=$1
out=$2
mkdir -p "$out"
ffmpeg -v error -y -i "$in" -map 0:v:0 -c copy -f hevc "$out/video.es"
ffmpeg -v error -y -i "$in" -map 0:a:0 -c copy -f data "$out/audio.es"
ffprobe -v error -select_streams v:0 -show_entries packet=size,pts_time,flags -of csv=p=0 \
	"$out/video.es" > "$out/video.pk"
ffprobe -v error -select_streams a:0 -show_entries packet=size,pts_time,flags -of csv=p=0 \
	"$in" > "$out/audio.pk"
python3 -I - "$out" << 'PY'
import struct, sys
d = sys.argv[1]
for kind in ("video", "audio"):
    es = open("%s/%s.es" % (d, kind), "rb").read()
    pos = 0
    with open("%s/%s.frm" % (d, kind), "wb") as o:
        for i, line in enumerate(open("%s/%s.pk" % (d, kind))):
            pts, size, flags = line.strip().split(",")
            size = int(size)
            ts = int(float(pts) * 1e6) if pts not in ("", "N/A") else i * 1000000 // 30
            o.write(struct.pack("<IBq", size, 1 if "K" in flags else 0, ts))
            o.write(es[pos:pos + size])
            pos += size
    assert pos == len(es), (kind, pos, len(es))
PY
