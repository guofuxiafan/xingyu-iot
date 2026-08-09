#!/usr/bin/env python3
"""Receive JPEG frames over TCP and keep WebSocket for ESP32 control messages."""

import asyncio
import os
import struct
from datetime import datetime
from pathlib import Path

import json as json_module

import websockets

WS_PORT = 8765
TCP_IMAGE_BASE_PORT = 8766
HTTP_PORT = 8081
MAX_FRAMES = 600
FRAME_CLEANUP_TRIGGER = 700
SAVE_QUEUE_SIZE = 60
CLEANUP_INTERVAL_SECONDS = 2
CLEANUP_BATCH_SIZE = 50
PERIODIC_FRAME_CLEANUP_ENABLED = os.getenv(
    "PERIODIC_FRAME_CLEANUP_ENABLED", "false"
).strip().lower() in {"1", "true", "yes", "on"}
CLIENT_DRAIN_TIMEOUT_SECONDS = 2
IMAGE_HEADER = struct.Struct("!4sBBBBIQIHHI")
IMAGE_MAGIC = b"XIMG"
IMAGE_VERSION = 1
IMAGE_TYPE_JPEG = 1
MAX_JPEG_SIZE = 900 * 1024

# Fixed routing:
# cam0 = CSI, cam1 = USB (direct Type-A1 or HUB), cam2 = second HUB USB.
BASE_DIR = Path(__file__).resolve().parent
CAPTURE_DIR = BASE_DIR.parent / "camera_frames"
FRAMES_DIRS = {
    0: CAPTURE_DIR / "cam0",
    1: CAPTURE_DIR / "cam1",
    2: CAPTURE_DIR / "cam2",
}

STREAM_ROUTES = {
    "/m": 0,
    "/l": 1,
    "/r": 2,
    "/stream_m": 0,
    "/stream_l": 1,
    "/stream_r": 2,
}

for frames_dir in FRAMES_DIRS.values():
    frames_dir.mkdir(parents=True, exist_ok=True)

latest_frames: dict[int, bytes] = {}
latest_frame_infos: dict[int, dict] = {}
frame_counters: dict[int, int] = {0: 0, 1: 0, 2: 0}
save_enabled: dict[int, bool] = {0: True, 1: True, 2: True}
save_queues: dict[int, asyncio.Queue] = {}
save_drop_counters: dict[int, int] = {0: 0, 1: 0, 2: 0}
save_locks: dict[int, asyncio.Lock] = {}
stop_cleanup_tasks: dict[int, asyncio.Task] = {}

active_ws_connections: dict[str, websockets.WebSocketServerProtocol] = {}
active_tcp_writers: dict[int, asyncio.StreamWriter] = {}


def normalize_jpeg(camera_id: int, jpeg_data: bytes) -> bytes:
    """Validate a JPEG and trim DMA padding if present."""
    if len(jpeg_data) < 16:
        raise ValueError(f"JPEG payload too short: cam{camera_id}, size={len(jpeg_data)}")

    # Some DMA/encoder paths can leave padding around an otherwise complete
    # JPEG. Normalize to the first SOI...EOI image so only decodable bytes are
    # published and written to disk.
    if jpeg_data[:2] != b"\xff\xd8" or jpeg_data[-2:] != b"\xff\xd9":
        soi = jpeg_data.find(b"\xff\xd8")
        eoi = jpeg_data.find(b"\xff\xd9", soi + 2) if soi >= 0 else -1
        if soi < 0 or eoi < 0:
            head = jpeg_data[:4].hex(" ")
            tail = jpeg_data[-4:].hex(" ")
            raise ValueError(
                f"Invalid JPEG payload: cam{camera_id}, size={len(jpeg_data)}, "
                f"head={head}, tail={tail}"
            )

        normalized_len = eoi + 2 - soi
        print(
            f"[TCP] cam{camera_id} normalized JPEG: "
            f"payload={len(jpeg_data)}, jpeg={normalized_len}, prefix={soi}, "
            f"suffix={len(jpeg_data) - (eoi + 2)}"
        )
        jpeg_data = jpeg_data[soi:eoi + 2]

    return jpeg_data


async def publish_frame(timestamp_ms: int, camera_id: int, jpeg_data: bytes) -> None:
    """Publish immediately and enqueue disk work without blocking TCP receive."""
    frame_counters[camera_id] = frame_counters.get(camera_id, 0) + 1
    if frame_counters[camera_id] % 200 == 0:
        print(
            f"[TCP] cam{camera_id} received {frame_counters[camera_id]} frames, "
            f"latest {len(jpeg_data)} bytes"
        )

    latest_frames[camera_id] = jpeg_data
    latest_frame_infos[camera_id] = {
        "camera_id": camera_id,
        "timestamp_ms": timestamp_ms,
        "size": len(jpeg_data),
        "filepath": "(save pending)" if save_enabled.get(camera_id, False) else "(save disabled)",
    }

    if save_enabled.get(camera_id, False):
        queue = save_queues.get(camera_id)
        if queue:
            if queue.full():
                queue.get_nowait()
                queue.task_done()
                save_drop_counters[camera_id] += 1
                if save_drop_counters[camera_id] % 100 == 1:
                    print(f"[save] cam{camera_id} queue full; dropped "
                          f"{save_drop_counters[camera_id]} pending frame(s)")
            queue.put_nowait((timestamp_ms, jpeg_data))


async def save_worker(camera_id: int) -> None:
    """Write queued frames serially so disk latency never blocks TCP receive."""
    queue = save_queues[camera_id]
    while True:
        timestamp_ms, jpeg_data = await queue.get()
        try:
            if not save_enabled.get(camera_id, False):
                continue
            async with save_locks[camera_id]:
                if not save_enabled.get(camera_id, False):
                    continue
                filepath = await asyncio.to_thread(
                    save_frame, timestamp_ms, camera_id, jpeg_data
                )
            info = latest_frame_infos.get(camera_id)
            if info and info.get("timestamp_ms") == timestamp_ms:
                info["filepath"] = str(filepath)
        except Exception as exc:
            print(f"[save] cam{camera_id} error: {exc}")
        finally:
            queue.task_done()


async def cleanup_worker() -> None:
    """Run retention cleanup independently from receive and preview paths."""
    while True:
        await asyncio.sleep(CLEANUP_INTERVAL_SECONDS)
        for camera_id in sorted(FRAMES_DIRS):
            try:
                await asyncio.to_thread(cleanup_old_frames, camera_id)
            except Exception as exc:
                print(f"[cleanup] cam{camera_id} error: {exc}")


def drain_save_queue(camera_id: int) -> int:
    """Discard frames queued before saving was stopped."""
    queue = save_queues.get(camera_id)
    if not queue:
        return 0
    dropped = 0
    while True:
        try:
            queue.get_nowait()
        except asyncio.QueueEmpty:
            break
        queue.task_done()
        dropped += 1
    return dropped


def delete_frame_snapshot(camera_id: int, files: tuple[Path, ...]) -> tuple[int, int]:
    """Delete only files captured in a stop-time cleanup snapshot."""
    deleted = 0
    failed = 0
    for path in files:
        try:
            path.unlink()
            deleted += 1
        except FileNotFoundError:
            continue
        except OSError as exc:
            failed += 1
            print(f"[cleanup] cam{camera_id} failed to delete {path}: {exc}")
    return deleted, failed


async def cleanup_stopped_camera(camera_id: int) -> None:
    """Wait for an in-flight save, then delete the stopped camera's images."""
    async with save_locks[camera_id]:
        files = tuple(FRAMES_DIRS[camera_id].glob("*.jpg"))
        print(f"[cleanup] cam{camera_id} stop cleanup started: {len(files)} files")
        deleted, failed = await asyncio.to_thread(
            delete_frame_snapshot, camera_id, files
        )
    print(
        f"[cleanup] cam{camera_id} stop cleanup completed: "
        f"deleted={deleted}, failed={failed}"
    )


def schedule_stop_cleanup(camera_id: int) -> None:
    """Schedule one tracked stop cleanup task per camera."""
    previous = stop_cleanup_tasks.get(camera_id)
    if previous and not previous.done():
        return
    task = asyncio.create_task(
        cleanup_stopped_camera(camera_id),
        name=f"stop-cleanup-cam{camera_id}",
    )
    stop_cleanup_tasks[camera_id] = task

    def remove_completed(completed: asyncio.Task) -> None:
        if stop_cleanup_tasks.get(camera_id) is completed:
            stop_cleanup_tasks.pop(camera_id, None)
        try:
            completed.result()
        except asyncio.CancelledError:
            return
        except Exception as exc:
            print(f"[cleanup] cam{camera_id} stop cleanup error: {exc}")

    task.add_done_callback(remove_completed)



def save_frame(timestamp_ms: int, camera_id: int, jpeg_data: bytes) -> Path:
    """Save JPEG frame to the fixed per-camera directory."""
    if camera_id not in FRAMES_DIRS:
        raise ValueError(f"Unsupported camera_id: {camera_id}")

    now = datetime.now()
    decisecond = now.microsecond // 100000
    filename = f"cam{camera_id}_{now.strftime('%Y%m%d_%H%M%S')}_{decisecond}_{timestamp_ms}.jpg"
    filepath = FRAMES_DIRS[camera_id] / filename
    with open(filepath, "wb") as f:
        f.write(jpeg_data)
    return filepath


def cleanup_old_frames(camera_id: int) -> None:
    """Delete oldest frames if total exceeds MAX_FRAMES for this camera directory."""
    frames_dir = FRAMES_DIRS[camera_id]
    files = sorted(frames_dir.glob("*.jpg"))
    if len(files) <= FRAME_CLEANUP_TRIGGER:
        return
    excess = len(files) - MAX_FRAMES
    if excess <= 0:
        return
    delete_count = min(excess, CLEANUP_BATCH_SIZE)

    deleted = 0
    for _ in range(delete_count):
        oldest = files.pop(0)
        oldest.unlink()
        deleted += 1
    print(f"[cleanup] cam{camera_id} deleted {deleted} old frames "
          f"({len(files)} remain)")


async def send_voice_to_esp32(text: str) -> bool:
    if not active_ws_connections:
        return False
    payload = json_module.dumps({"items": [{"text": text}]}, ensure_ascii=False)
    disconnected = []
    sent_count = 0
    for client_ip, ws in list(active_ws_connections.items()):
        try:
            await ws.send(payload)
            sent_count += 1
        except (
            websockets.exceptions.ConnectionClosed,
            websockets.exceptions.ConnectionClosedOK,
            websockets.exceptions.ConnectionClosedError,
        ):
            disconnected.append(client_ip)
    for ip in disconnected:
        active_ws_connections.pop(ip, None)
    return sent_count > 0


async def websocket_handler(websocket):
    """Keep the low-bandwidth bidirectional ESP32 control connection."""
    client_ip = websocket.remote_address[0] if websocket.remote_address else "unknown"
    print(f"[WS] Client connected from {client_ip}")
    active_ws_connections[client_ip] = websocket

    try:
        async for message in websocket:
            if isinstance(message, bytes):
                print(f"[WS] Ignored unexpected binary control message ({len(message)} bytes)")

    except websockets.exceptions.ConnectionClosed:
        print(f"[WS] Client {client_ip} disconnected")
        if active_ws_connections.get(client_ip) is websocket:
            active_ws_connections.pop(client_ip, None)
    except Exception as e:
        print(f"[WS] Error: {e}")
        if active_ws_connections.get(client_ip) is websocket:
            active_ws_connections.pop(client_ip, None)

    if active_ws_connections.get(client_ip) is websocket:
        active_ws_connections.pop(client_ip, None)
    print("[WS] Waiting for new connection...")


async def tcp_image_handler(
    reader: asyncio.StreamReader,
    writer: asyncio.StreamWriter,
    expected_camera_id: int,
) -> None:
    """Receive a sequence of framed JPEG images from one camera connection."""
    peer = writer.get_extra_info("peername")
    previous_writer = active_tcp_writers.get(expected_camera_id)
    if previous_writer and previous_writer is not writer:
        print(f"[TCP] cam{expected_camera_id} replacing stale connection")
        previous_writer.close()
    active_tcp_writers[expected_camera_id] = writer
    print(f"[TCP] cam{expected_camera_id} connected from {peer}")
    try:
        while True:
            raw_header = await reader.readexactly(IMAGE_HEADER.size)
            (magic, version, message_type, camera_id, flags, sequence,
             timestamp_us, payload_len, width, height, crc32) = IMAGE_HEADER.unpack(raw_header)
            del flags, crc32

            if magic != IMAGE_MAGIC or version != IMAGE_VERSION or message_type != IMAGE_TYPE_JPEG:
                raise ValueError(
                    f"invalid header magic={magic!r}, version={version}, type={message_type}"
                )
            if camera_id != expected_camera_id:
                raise ValueError(
                    f"port camera mismatch: expected cam{expected_camera_id}, got cam{camera_id}"
                )
            if not 0 < payload_len <= MAX_JPEG_SIZE:
                raise ValueError(f"invalid JPEG length: {payload_len}")

            jpeg_data = normalize_jpeg(camera_id, await reader.readexactly(payload_len))
            await publish_frame(timestamp_us // 1000, camera_id, jpeg_data)

            if sequence and sequence % 1000 == 0:
                print(f"[TCP] cam{camera_id} seq={sequence}, {width}x{height}")
    except asyncio.IncompleteReadError:
        print(f"[TCP] cam{expected_camera_id} disconnected")
    except (ConnectionResetError, ValueError, struct.error) as exc:
        print(f"[TCP] cam{expected_camera_id} connection error: {exc}")
    finally:
        if active_tcp_writers.get(expected_camera_id) is writer:
            active_tcp_writers.pop(expected_camera_id, None)
        writer.close()
        try:
            await writer.wait_closed()
        except Exception:
            pass


async def send_mjpeg_stream(writer: asyncio.StreamWriter, camera_id: int) -> None:
    boundary = "frame"
    writer.write(
        b"HTTP/1.1 200 OK\r\n"
        b"Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
        b"Cache-Control: no-cache, no-store, must-revalidate\r\n"
        b"Connection: close\r\n"
        b"\r\n"
    )
    await asyncio.wait_for(writer.drain(), timeout=CLIENT_DRAIN_TIMEOUT_SECONDS)

    last_counter = -1
    while True:
        counter = frame_counters.get(camera_id, 0)
        frame = latest_frames.get(camera_id)
        if not frame or counter == last_counter:
            await asyncio.sleep(0.01)
            continue
        last_counter = counter

        frame_bytes = (
            f"--{boundary}\r\n"
            f"Content-Type: image/jpeg\r\n"
            f"Content-Length: {len(frame)}\r\n\r\n"
        ).encode() + frame + b"\r\n"

        try:
            writer.write(frame_bytes)
            await asyncio.wait_for(
                writer.drain(), timeout=CLIENT_DRAIN_TIMEOUT_SECONDS
            )
        except (asyncio.TimeoutError, ConnectionResetError, BrokenPipeError):
            break


def render_index() -> bytes:
    html = (
        "<!DOCTYPE html>\n"
        "<html>\n"
        "<head>\n"
        "<title>ESP32-P4 Camera Preview</title>\n"
        "<style>\n"
        "body { font-family: Arial; text-align: center; margin: 0; padding: 20px; background: #1a1a1a; color: #fff; }\n"
        "h1 { margin-bottom: 20px; }\n"
        ".cameras { display: flex; flex-wrap: wrap; justify-content: center; gap: 20px; }\n"
        ".camera-card { background: #2a2a2a; border-radius: 10px; padding: 15px; }\n"
        ".camera-card h2 { font-size: 16px; margin: 0 0 10px 0; }\n"
        "img { max-width: 400px; border: 2px solid #444; border-radius: 8px; }\n"
        "</style>\n"
        "</head>\n"
        "<body>\n"
        "<h1>ESP32-P4 Camera Preview</h1>\n"
        '<div class="cameras">\n'
        '  <div class="camera-card"><h2>CSI (cam0)</h2><img src="/stream_m" alt="cam0"></div>\n'
        '  <div class="camera-card"><h2>USB (cam1)</h2><img src="/stream_l" alt="cam1"></div>\n'
        '  <div class="camera-card"><h2>HOST3 (cam2)</h2><img src="/stream_r" alt="cam2"></div>\n'
        "</div>\n"
        '<div class="voice-control" style="margin-top:30px;padding:15px;background:#2a2a2a;border-radius:10px;display:inline-block;">\n'
        '<h2 style="font-size:16px;margin:0 0 10px 0;">Voice to ESP32</h2>\n'
        '<input id="voiceText" type="text" placeholder="Enter text to speak..." style="padding:8px;width:300px;border:1px solid #444;border-radius:5px;background:#333;color:#fff;">\n'
        '<button onclick="sendVoice()" style="padding:8px 16px;margin-left:8px;background:#007acc;color:#fff;border:none;border-radius:5px;cursor:pointer;">Send</button>\n'
        '<span id="voiceStatus" style="margin-left:10px;color:#888;"></span>\n'
        "</div>\n"
        "<script>\n"
        "async function sendVoice() {\n"
        "  const text = document.getElementById('voiceText').value;\n"
        "  const status = document.getElementById('voiceStatus');\n"
        "  if (!text) { status.textContent = 'Please enter text'; status.style.color = 'red'; return; }\n"
        "  status.textContent = 'Sending...'; status.style.color = '#888';\n"
        "  try {\n"
        "    const resp = await fetch('/voice', {method:'POST', headers:{'Content-Type':'application/json'}, body:JSON.stringify({text})});\n"
        "    const data = await resp.json();\n"
        "    if (data.ok) { status.textContent = 'Sent!'; status.style.color = 'lime'; }\n"
        "    else { status.textContent = data.message; status.style.color = 'orange'; }\n"
        "  } catch(e) { status.textContent = 'Error: ' + e.message; status.style.color = 'red'; }\n"
        "}\n"
        "</script>\n"
        "</body>\n"
        "</html>\n"
    )
    return html.encode()


async def _handle_save_api(action: str, body: dict) -> dict:
    """Handle /api/save/start and /api/save/stop requests."""
    raw = body.get("camera_id")
    if raw is None:
        return {"ok": False, "camera_id": None, "message": "missing camera_id"}

    camera_ids = raw if isinstance(raw, list) else [raw]
    valid = [c for c in camera_ids if c in FRAMES_DIRS]
    invalid = [c for c in camera_ids if c not in FRAMES_DIRS]

    if invalid:
        return {"ok": False, "camera_id": invalid[0] if len(invalid) == 1 else invalid,
                "message": f"invalid camera_id: {invalid}"}

    enable = action == "start"
    if enable:
        for c in valid:
            cleanup_task = stop_cleanup_tasks.get(c)
            if cleanup_task:
                await cleanup_task
            save_enabled[c] = True
            print(f"[save] cam{c} saving started")
    else:
        for c in valid:
            save_enabled[c] = False
            dropped = drain_save_queue(c)
            print(f"[save] cam{c} saving stopped; dropped {dropped} queued frame(s)")
            schedule_stop_cleanup(c)
    label = "started" if enable else "stopped"
    names = ", ".join(f"cam{c}" for c in valid)
    response = {
        "ok": True,
        "camera_id": camera_ids if isinstance(raw, list) else raw,
        "message": f"save {label} for {names}",
    }
    if not enable:
        response["cleanup_scheduled"] = True
    return response


async def http_handler(reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
    """Handle HTTP requests for MJPEG streams and index page."""
    try:
        request = await reader.read(4096)
        if not request:
            return

        # POST 请求可能分包到达，循环读到 \r\n\r\n 收齐 headers，再按 Content-Length 补读 body
        if request.startswith(b"POST "):
            while b"\r\n\r\n" not in request:
                chunk = await reader.read(4096)
                if not chunk:
                    break
                request += chunk
            headers_end = request.find(b"\r\n\r\n")
            if headers_end >= 0:
                body_start = headers_end + 4
                cl_pos = request.find(b"Content-Length:")
                if cl_pos >= 0:
                    cl_end = request.find(b"\r\n", cl_pos)
                    cl_str = request[cl_pos + 15:cl_end].strip()
                    try:
                        content_length = int(cl_str)
                        remaining = content_length - (len(request) - body_start)
                        if remaining > 0:
                            request += await reader.readexactly(remaining)
                    except (ValueError, asyncio.IncompleteReadError):
                        pass
        request_line = request.decode(errors="replace").split("\r\n")[0]
        matched_cam = None
        for route, cam_id in STREAM_ROUTES.items():
            if f"GET {route}" in request_line:
                matched_cam = cam_id
                break

        if matched_cam is not None:
            await send_mjpeg_stream(writer, matched_cam)
        elif "GET /api/camera/status" in request_line:
            response = json_module.dumps({
                "any_connected": bool(active_ws_connections),
            })
            writer.write(
                b"HTTP/1.1 200 OK\r\n"
                b"Content-Type: application/json\r\n"
                b"Content-Length: " + str(len(response)).encode() + b"\r\n"
                b"Connection: close\r\n"
                b"\r\n"
            )
            writer.write(response.encode())
            await writer.drain()
        elif b"GET / " in request or b"GET /" in request:
            body = render_index()
            writer.write(
                b"HTTP/1.1 200 OK\r\n"
                b"Content-Type: text/html\r\n"
                b"Content-Length: " + str(len(body)).encode() + b"\r\n"
                b"Connection: close\r\n"
                b"\r\n"
            )
            writer.write(body)
            await writer.drain()
        elif "POST /voice" in request_line:
            try:
                body_start = request.find(b"\r\n\r\n")
                if body_start >= 0:
                    raw_body = request[body_start + 4:]
                    data = json_module.loads(raw_body.decode(errors="replace"))
                else:
                    data = {}
                text = data.get("text", "")
                if not text:
                    response = json_module.dumps({"ok": False, "message": "missing text field"})
                    writer.write(
                        b"HTTP/1.1 400 Bad Request\r\n"
                        b"Content-Type: application/json\r\n"
                        b"Content-Length: " + str(len(response)).encode() + b"\r\n"
                        b"\r\n"
                    )
                    writer.write(response.encode())
                    await writer.drain()
                    return
                if not active_ws_connections:
                    response = json_module.dumps({"ok": False, "message": "no ESP32 connected"})
                    writer.write(
                        b"HTTP/1.1 503 Service Unavailable\r\n"
                        b"Content-Type: application/json\r\n"
                        b"Content-Length: " + str(len(response)).encode() + b"\r\n"
                        b"\r\n"
                    )
                    writer.write(response.encode())
                    await writer.drain()
                    return
                success = await send_voice_to_esp32(text)
                response = json_module.dumps({"ok": success, "message": "sent" if success else "send failed"})
                writer.write(
                    b"HTTP/1.1 200 OK\r\n"
                    b"Content-Type: application/json\r\n"
                    b"Content-Length: " + str(len(response)).encode() + b"\r\n"
                    b"\r\n"
                )
                writer.write(response.encode())
                await writer.drain()
            except Exception:
                response = json_module.dumps({"ok": False, "message": "invalid JSON"})
                writer.write(
                    b"HTTP/1.1 400 Bad Request\r\n"
                    b"Content-Type: application/json\r\n"
                    b"Content-Length: " + str(len(response)).encode() + b"\r\n"
                    b"\r\n"
                )
                writer.write(response.encode())
                await writer.drain()
        elif "POST /api/v1/fitness/coaching-events" in request_line:
            try:
                body_start = request.find(b"\r\n\r\n")
                if body_start >= 0:
                    raw_body = request[body_start + 4:]
                    data = json_module.loads(raw_body.decode(errors="replace"))
                else:
                    data = {}
                event = data if isinstance(data, dict) else {}
                # fitagent1 发送扁平格式 {"suggestion": "..."}，也兼容嵌套 coaching 格式
                suggestion = event.get("suggestion", "")
                if not suggestion and isinstance(event.get("coaching"), dict):
                    suggestion = event["coaching"].get("suggestion", "")
                event_id = event.get("event_id", "")
                if not suggestion:
                    response = json_module.dumps({"accepted": False, "event_id": event_id, "error": "missing suggestion"})
                    writer.write(
                        b"HTTP/1.1 400 Bad Request\r\n"
                        b"Content-Type: application/json\r\n"
                        b"Content-Length: " + str(len(response)).encode() + b"\r\n"
                        b"\r\n"
                    )
                    writer.write(response.encode())
                    await writer.drain()
                    return
                if active_ws_connections:
                    await send_voice_to_esp32(suggestion)
                    response = json_module.dumps({"accepted": True, "event_id": event_id})
                    status_line = b"HTTP/1.1 200 OK\r\n"
                else:
                    response = json_module.dumps({"accepted": False, "event_id": event_id, "error": "no ESP32 connected"})
                    status_line = b"HTTP/1.1 503 Service Unavailable\r\n"
                writer.write(
                    status_line +
                    b"Content-Type: application/json\r\n"
                    b"Content-Length: " + str(len(response)).encode() + b"\r\n"
                    b"\r\n"
                )
                writer.write(response.encode())
                await writer.drain()
            except Exception:
                response = json_module.dumps({"accepted": False, "event_id": "", "error": "invalid JSON"})
                writer.write(
                    b"HTTP/1.1 400 Bad Request\r\n"
                    b"Content-Type: application/json\r\n"
                    b"Content-Length: " + str(len(response)).encode() + b"\r\n"
                    b"\r\n"
                )
                writer.write(response.encode())
                await writer.drain()
        elif "POST /api/save/" in request_line:
            body_start = request.find(b"\r\n\r\n")
            raw_body = request[body_start + 4:] if body_start >= 0 else b"{}"
            try:
                data = json_module.loads(raw_body.decode(errors="replace"))
            except Exception:
                data = {}
            action = "start" if " /api/save/start " in request_line else "stop"
            response = json_module.dumps(await _handle_save_api(action, data))
            status = b"HTTP/1.1 200 OK\r\n" if response.startswith('{"ok": true') else b"HTTP/1.1 400 Bad Request\r\n"
            writer.write(
                status +
                b"Content-Type: application/json\r\n"
                b"Content-Length: " + str(len(response)).encode() + b"\r\n"
                b"\r\n"
            )
            writer.write(response.encode())
            await writer.drain()
        else:
            writer.write(
                b"HTTP/1.1 404 Not Found\r\n"
                b"Content-Length: 0\r\n"
                b"Connection: close\r\n"
                b"\r\n"
            )
            await writer.drain()

    except Exception as e:
        print(f"[HTTP] Error: {e}")
    finally:
        writer.close()
        try:
            await writer.wait_closed()
        except Exception:
            pass


async def main():
    """Start TCP image, WebSocket control, and HTTP preview servers."""
    background_tasks = []
    for camera_id in sorted(FRAMES_DIRS):
        save_queues[camera_id] = asyncio.Queue(maxsize=SAVE_QUEUE_SIZE)
        save_locks[camera_id] = asyncio.Lock()
        background_tasks.append(asyncio.create_task(save_worker(camera_id)))
    if PERIODIC_FRAME_CLEANUP_ENABLED:
        background_tasks.append(asyncio.create_task(cleanup_worker()))
        print("[cleanup] periodic frame cleanup enabled")
    else:
        print("[cleanup] periodic frame cleanup disabled")

    servers = [await asyncio.start_server(http_handler, "0.0.0.0", HTTP_PORT)]
    print(f"[HTTP] Preview page: http://localhost:{HTTP_PORT}/")
    print(f"[HTTP] CSI stream:   http://localhost:{HTTP_PORT}/stream_m")
    print(f"[HTTP] HOST2 stream: http://localhost:{HTTP_PORT}/stream_l")
    print(f"[HTTP] HOST3 stream: http://localhost:{HTTP_PORT}/stream_r")

    servers.append(await websockets.serve(websocket_handler, "0.0.0.0", WS_PORT))
    print(f"[WS] Control server running on ws://0.0.0.0:{WS_PORT}")

    for camera_id in sorted(FRAMES_DIRS):
        port = TCP_IMAGE_BASE_PORT + camera_id
        servers.append(await asyncio.start_server(
            lambda r, w, cam=camera_id: tcp_image_handler(r, w, cam),
            "0.0.0.0",
            port,
        ))
        print(f"[TCP] cam{camera_id} image server: 0.0.0.0:{port} -> {FRAMES_DIRS[camera_id]}")
    print("[Server] Waiting for ESP32-P4 connections...")

    try:
        await asyncio.Future()
    finally:
        for task in background_tasks:
            task.cancel()
        for task in stop_cleanup_tasks.values():
            task.cancel()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        print("\n[Server] Shutting down...")
