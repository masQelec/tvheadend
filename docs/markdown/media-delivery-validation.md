# Media delivery validation

Use an isolated Tvheadend configuration and fixture provider for
`support/test_iptv_hls_delivery.py`. Supply a complete pass-profile reference
with the initial SDT and all complete terminal TS packets. Compare the selected
audio and video PIDs across clear HLS, AES-128, HTTP 503 and partial downloads.
Keep a separate default-queue test with a slow client and a concurrent reader.
The slow connection must end at a packet boundary, and a fresh request must
receive a complete stream.

For DVR downloads, run the segment-view and FAT32 policy unit tests and use a
disposable fixture with multiple segments. Check ownership and the permission
to view failed recordings even when an unavailable file reappears. Verify
ticket path binding, boundary-spanning ranges, an offset above 4 GiB, and EOF.
A request against an active recording sees the size at open time. HTSP handles
opened against an active recording can reach EOF at a rotation. Completed
recordings support segmented playback.

Native HTTP can reconnect after a completed HTTP response. PES handling
therefore requires a separate end-of-emission signal before it can flush an
unbounded pending PES. Stopping an individual recording does not end a mux
shared by other subscribers.
