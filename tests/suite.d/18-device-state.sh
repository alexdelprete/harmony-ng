# Device state (docs/API.md section 13): the rules on a fake clock (state table, bt_link, probe
# results, lookups, entries and events, save checks, reports), then hub_daemon_test with local listeners
echo "[-] Running device state tests..."
# Which state the activity machine may use after a command of the Hub (state_rule.h), on a simulated clock
build_test -Wall -Wextra -O1 -g -o "$BUILD_DIR/test_state_rule" "$SCRIPT_DIR/test_state_rule.c" && "$BUILD_DIR/test_state_rule"
build_test -Wall -Wextra -O1 -g -DTEST_HARNESS=1 -I"$REPO_ROOT/payload/source" -o "$BUILD_DIR/test_device_state" \
    "$SCRIPT_DIR/test_device_state.c" "$REPO_ROOT"/payload/source/{config_sanitize,timezone_db,cJSON}.c -lm -lpthread \
    && "$BUILD_DIR/test_device_state"
# Now Playing v2 device_state extensions (docs/NOW_PLAYING_DESIGN.md sections 2 & 4, compiled with flag on)
build_test -Wall -Wextra -O1 -g -DTEST_HARNESS=1 -DHARMONY_NOW_PLAYING_V2=1 -I"$REPO_ROOT/payload/source" -o "$BUILD_DIR/test_device_state_np" \
    "$SCRIPT_DIR/test_device_state_np.c" "$REPO_ROOT"/payload/source/{config_sanitize,timezone_db,cJSON}.c -lm -lpthread \
    && "$BUILD_DIR/test_device_state_np"
build_test -Wall -Wextra -O1 -g -DHARMONY_NOW_PLAYING_V2=1 -I"$REPO_ROOT/payload/source" -o "$BUILD_DIR/test_media_now_playing" \
    "$SCRIPT_DIR/test_media_now_playing.c" "$REPO_ROOT/payload/source/media_now_playing.c" \
    && "$BUILD_DIR/test_media_now_playing"
# Now Playing v2 cover encoder, helper, and cache (docs/NOW_PLAYING_DESIGN.md section 6)
build_test -Wall -Wextra -O1 -g -I"$REPO_ROOT/payload/source" -o "$BUILD_DIR/test_cover_png" \
    "$SCRIPT_DIR/test_cover_png.c" "$REPO_ROOT/payload/source/cover_png.c" "$REPO_ROOT/payload/source/sha256.c" \
    && "$BUILD_DIR/test_cover_png"
build_test -Wall -Wextra -O1 -g -DHARMONY_NOW_PLAYING_V2=1 -I"$REPO_ROOT/payload/source" -o "$BUILD_DIR/test_media_cover" \
    "$SCRIPT_DIR/test_media_cover.c" "$REPO_ROOT/payload/source/media_cover.c" -lpthread \
    && "$BUILD_DIR/test_media_cover"
build_test -Wall -Wextra -O1 -DNDEBUG -I"$REPO_ROOT/payload/source" -o "$BUILD_DIR/hub_cover_test" \
    "$REPO_ROOT/payload/source/hub_cover.c" "$REPO_ROOT/payload/source/cover_png.c" "$REPO_ROOT/payload/source/sha256.c"
python3 - <<PY
import base64, os, re, struct, subprocess, tempfile
small_b64 = "/9j/4AAQSkZJRgABAQAASABIAAD/4QBMRXhpZgAATU0AKgAAAAgAAYdpAAQAAAABAAAAGgAAAAAAA6ABAAMAAAABAAEAAKACAAQAAAABAAAAEKADAAQAAAABAAAAEAAAAAD/7QA4UGhvdG9zaG9wIDMuMAA4QklNBAQAAAAAAAA4QklNBCUAAAAAABDUHYzZjwCyBOmACZjs+EJ+/8AAEQgAEAAQAwEiAAIRAQMRAf/EAB8AAAEFAQEBAQEBAAAAAAAAAAABAgMEBQYHCAkKC//EALUQAAIBAwMCBAMFBQQEAAABfQECAwAEEQUSITFBBhNRYQcicRQygZGhCCNCscEVUtHwJDNicoIJChYXGBkaJSYnKCkqNDU2Nzg5OkNERUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6g4SFhoeIiYqSk5SVlpeYmZqio6Slpqeoqaqys7S1tre4ubrCw8TFxsfIycrS09TV1tfY2drh4uPk5ebn6Onq8fLz9PX29/j5+v/EAB8BAAMBAQEBAQEBAQEAAAAAAAABAgMEBQYHCAkKC//EALURAAIBAgQEAwQHBQQEAAECdwABAgMRBAUhMQYSQVEHYXETIjKBCBRCkaGxwQkjM1LwFWJy0QoWJDThJfEXGBkaJicoKSo1Njc4OTpDREVGR0hJSlNUVVZXWFlaY2RlZmdoaWpzdHV2d3h5eoKDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uLj5OXm5+jp6vLz9PX29/j5+v/bAEMABgYGBgYGCgYGCg4KCgoOEg4ODg4SFxISEhISFxwXFxcXFxccHBwcHBwcHCIiIiIiIicnJycnLCwsLCwsLCwsLP/bAEMBBwcHCwoLEwoKEy4fGh8uLi4uLi4uLi4uLi4uLi4uLi4uLi4uLi4uLi4uLi4uLi4uLi4uLi4uLi4uLi4uLi4uLv/dAAQAAf/aAAwDAQACEQMRAD8AwKKKK+8Piz//2Q=="
with tempfile.TemporaryDirectory() as td:
    ok_jpg = os.path.join(td, "ok.jpg")
    out_png = os.path.join(td, "out.png")
    big_jpg = os.path.join(td, "big.jpg")
    big_png = os.path.join(td, "big.png")
    open(ok_jpg, "wb").write(base64.b64decode(small_b64))
    res = subprocess.run(["$BUILD_DIR/hub_cover_test", ok_jpg, out_png], capture_output=True, text=True, check=True)
    m = re.match(r"^([0-9a-f]{16}) (\d+) (\d+)\s*$", res.stdout.strip())
    assert m and 0 < int(m.group(2)) <= 8192 and 1 <= int(m.group(3)) <= 64, res.stdout
    png = open(out_png, "rb").read()
    assert png.startswith(b"\x89PNG\r\n\x1a\n") and len(png) == int(m.group(2))
    big = b"\xff\xd8\xff\xe0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00\xff\xc0\x00\x0b\x08" + struct.pack(">HH", 1025, 1025) + b"\x01\x01\x11\x00\xff\xd9"
    open(big_jpg, "wb").write(big)
    res_big = subprocess.run(["$BUILD_DIR/hub_cover_test", big_jpg, big_png], capture_output=True, text=True)
    assert res_big.returncode != 0 and not os.path.exists(big_png), (res_big.returncode, res_big.stdout, res_big.stderr)
print("[+] hub_cover_test: valid JPEG encoded and 1025x1025 rejected")
PY
python3 "$SCRIPT_DIR/test_device_state_hub.py"
# Reports (13.4): the three ways in, their answers, admin only, size limits
python3 "$SCRIPT_DIR/test_device_state_reports.py"
# Now Playing v2 end-to-end with -DHARMONY_NOW_PLAYING_V2=1 (REST, WebSocket, MQTT, plugin, HA, keys)
python3 "$SCRIPT_DIR/test_now_playing_v2.py"
