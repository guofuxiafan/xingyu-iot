"""Saving state and cleanup tests for the local camera receiver."""

import asyncio
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from imagebase import ws_server


class SaveStateTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.frames_dir = Path(self.temporary.name) / "cam0"
        self.frames_dir.mkdir()
        self.frames_patch = patch.object(
            ws_server, "FRAMES_DIRS", {0: self.frames_dir}
        )
        self.frames_patch.start()
        ws_server.save_enabled.clear()
        ws_server.save_enabled[0] = True
        ws_server.save_queues.clear()
        ws_server.save_queues[0] = asyncio.Queue()
        ws_server.save_locks.clear()
        ws_server.save_locks[0] = asyncio.Lock()
        ws_server.stop_cleanup_tasks.clear()

    async def asyncTearDown(self):
        tasks = list(ws_server.stop_cleanup_tasks.values())
        if tasks:
            await asyncio.gather(*tasks, return_exceptions=True)
        ws_server.stop_cleanup_tasks.clear()
        self.frames_patch.stop()
        self.temporary.cleanup()

    async def test_save_worker_discards_frame_after_stop(self):
        ws_server.save_enabled[0] = False
        ws_server.save_queues[0].put_nowait((123, b"jpeg"))
        worker = asyncio.create_task(ws_server.save_worker(0))
        await asyncio.wait_for(ws_server.save_queues[0].join(), timeout=1)
        worker.cancel()
        await asyncio.gather(worker, return_exceptions=True)

        self.assertEqual(list(self.frames_dir.glob("*.jpg")), [])

    async def test_stop_drains_queue_and_cleans_existing_images(self):
        for index in range(3):
            (self.frames_dir / f"old-{index}.jpg").write_bytes(b"jpeg")
        ws_server.save_queues[0].put_nowait((123, b"queued"))

        response = await ws_server._handle_save_api("stop", {"camera_id": 0})
        cleanup = ws_server.stop_cleanup_tasks[0]

        self.assertTrue(response["cleanup_scheduled"])
        self.assertFalse(ws_server.save_enabled[0])
        self.assertTrue(ws_server.save_queues[0].empty())
        await cleanup
        self.assertEqual(list(self.frames_dir.glob("*.jpg")), [])

    async def test_start_waits_for_stop_cleanup_before_enabling_save(self):
        release_cleanup = asyncio.Event()

        async def delayed_cleanup(camera_id):
            await release_cleanup.wait()

        with patch.object(
            ws_server, "cleanup_stopped_camera", delayed_cleanup
        ):
            await ws_server._handle_save_api("stop", {"camera_id": 0})
            start = asyncio.create_task(
                ws_server._handle_save_api("start", {"camera_id": 0})
            )
            await asyncio.sleep(0)
            self.assertFalse(ws_server.save_enabled[0])
            self.assertFalse(start.done())
            release_cleanup.set()
            await start

        self.assertTrue(ws_server.save_enabled[0])


if __name__ == "__main__":
    unittest.main()
