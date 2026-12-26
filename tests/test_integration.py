"""Source/config regression checks; these are NOT hardware or AOSP build tests."""
from pathlib import Path
import json
import re
import unittest
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]

def read(path):
    return (ROOT / path).read_text(encoding="utf-8")

class IntegrationTests(unittest.TestCase):
    def test_mouse_packaged_and_has_domain(self):
        mk = read("device/h96proplus/device.mk")
        self.assertRegex(mk, r"irkeymap\s*\\\s*h96mouse")
        self.assertIn("/usr/keylayout/h96-remote.kl", mk)
        self.assertIn("h96mouse_exec", read("device/h96proplus/sepolicy/file_contexts"))
        self.assertIn("init_daemon_domain(h96mouse)", read("device/h96proplus/sepolicy/h96mouse.te"))
        self.assertNotIn("vendor_init", read("device/h96proplus/h96mouse/h96mouse.rc"))
        self.assertIn('init_rc: ["h96mouse.rc"]', read("device/h96proplus/h96mouse/Android.bp"))

    def test_raw_ir_and_measured_toggle(self):
        dts = read("dt/meson-gxm-h96proplus.dts")
        self.assertRegex(dts, r'&ir\s*\{\s*compatible = "amlogic,meson-gxbb-ir"')
        self.assertRegex(read("device/h96proplus/remote/h96-remote.map"),
                         r"(?m)^0x100\s+183\b")
        self.assertIn("CONFIG_INPUT_UINPUT=y", read("kernel/config/h96proplus_defconfig"))

    def test_power_button_sleeps_and_never_powers_off(self):
        # full power-off restarts this board by itself, so the patch that maps POWER to it stays out
        root = ET.fromstring(read("device/h96proplus/overlay/frameworks/base/core/res/res/values/config.xml"))
        self.assertEqual(root.find("./integer[@name='config_shortPressOnPowerBehavior']").text, "1")
        self.assertEqual(root.find("./integer[@name='config_longPressOnPowerBehavior']").text, "0")
        entries = {}

        def collect(node):
            if isinstance(node, dict):
                if "file" in node:
                    entries[node["file"]] = node
                node = list(node.values())
            if isinstance(node, list):
                for item in node:
                    collect(item)
        collect(json.loads(read("aosp-patches/series.json")))
        self.assertNotEqual(entries["0012-framework-short-power-clean-shutdown.patch"].get("status"), "active")

    def test_kernel_series_is_complete(self):
        series = json.loads(read("kernel/patches/series.json"))
        steps = series["active"]
        self.assertEqual([s["step"] for s in steps], list(range(1, len(steps) + 1)))
        for s in steps:
            self.assertTrue((ROOT / "kernel/patches" / s.get("file", s.get("copy"))).is_file(), s)
        known = {s["file"] for s in steps + series["not_applied"] if "file" in s}
        on_disk = {p.relative_to(ROOT / "kernel/patches").as_posix()
                   for p in (ROOT / "kernel/patches").rglob("*.patch")}
        self.assertEqual(on_disk - known, set())

    def test_boot_image_command_line(self):
        cmd = read("build/mkbootimg.sh")
        # without it the box shows nothing when it was switched on before the TV
        self.assertIn("video=Composite-1:d", cmd)
        # belongs to test starts from memory only (tools/vdectest/kexec-try.sh)
        self.assertNotIn("cma=", cmd)

    def test_capture_is_queued_before_streamon(self):
        src = read("aosp-overlay/external/v4l2_codec2/v4l2/V4L2Decoder.cpp")
        start = src.split("bool V4L2Decoder::startOutputQueue(", 1)[1].split("void V4L2Decoder::decode(", 1)[0]
        # the driver's own buffers; those of the surface arrive later, one by one
        copying = start.split("return true;", 1)[1]
        self.assertLess(copying.index("queueMMap()"), copying.index("mOutputQueue->streamon()"))
        self.assertLess(start.index("mDecodedMmapFrames.pop()"), start.index("deallocateBuffers()"))
        self.assertLess(start.index("deallocateBuffers()"), start.index("setupOutputFormat("))
        flush = src.split("void V4L2Decoder::flush()", 1)[1].split("void V4L2Decoder::serviceDeviceTask", 1)[0]
        self.assertLess(flush.index("queueMMap()"), flush.index("mOutputQueue->streamon()"))
        self.assertLess(flush.index("queueBlock(slot)"), flush.index("mOutputQueue->streamon()"))
        self.assertIn("mDecodedMmapFrames.push(std::move(dequeuedBuffer))", src)

    def test_direct_output_only_where_the_driver_picks_the_buffers(self):
        src = read("aosp-overlay/external/v4l2_codec2/v4l2/V4L2Decoder.cpp")
        rule = src.split("bool V4L2Decoder::canOutputDirectly()", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("mCodec != VideoCodec::VP9 && mCodec != VideoCodec::HEVC", rule)
        self.assertIn("isForSurface()", rule)
        # the kernel has only the length of the first plane to know that all of it is there
        queue = src.split("bool V4L2Decoder::queueBlock(", 1)[1].split("\n}\n", 1)[0]
        self.assertLess(queue.index("setPlaneSize(0, dmabufSize(fds[0]))"), queue.index("queueDMABuf(fds)"))
        # a new block is looked at before the decoder may write into it
        ready = src.split("void V4L2Decoder::onVideoFrameReady(", 1)[1].split("\n}\n", 1)[0]
        self.assertLess(ready.index("layoutFits("), ready.index("queueBlock("))

    def test_copy_unmaps_and_allocator_reports_errors(self):
        src = read("aosp-overlay/external/v4l2_codec2/v4l2/V4L2Decoder.cpp")
        method = src.split("void V4L2Decoder::tryOutputDecodedFrame()", 1)[1].split("bool V4L2Decoder::copyMmapFrame", 1)[0]
        self.assertLess(method.index("copyMmapFrame(src, frame.get())"), method.index("mOutputCb.Run"))
        self.assertNotIn("C2GraphicView view =", method)
        pool = read("aosp-overlay/external/v4l2_codec2/components/VideoFramePool.cpp")
        self.assertIn("C2MemoryUsage::CPU_WRITE", pool)
        error = pool.split("if (err != C2_OK) {", 1)[1].split("ALOG_ASSERT(block", 1)[0]
        self.assertIn("mClientWeakThis, std::nullopt", error)
        self.assertIn("if (mBuffers.size() < mMaxBufferCount)", pool)

if __name__ == "__main__":
    unittest.main()
