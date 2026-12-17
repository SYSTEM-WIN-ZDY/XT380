# SPDX-License-Identifier: Apache-2.0
"""Regression fixtures for correlating Wayland callback and Mesa ledgers."""

from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest

from attribute_mesa_client import CLIENT_MAGIC, DONE, END, RECORD, REQUEST, TIMELINE, correlate_client
from attribute_render_thread import DRM, EXEC, POLL, SPAN, WAYLAND_DISPATCH
from attribute_submit_gaps import HEADER, MS
from attribute_wayland_frames import Frame, SYNC_SPAN, SYNC_SPAN_WITH_SERIAL, read_sync, sync_summary


PID, TID, SURFACE, CALLBACK = 4, 32, 17, 21


def ledger(magic, layout, records):
    return HEADER.pack(magic, len(records), 0, PID, layout.size) + b''.join(layout.pack(*row) for row in records)


def frames_and_sync():
    frames, replies = [], []
    for index, base in enumerate((100, 150, 200), 1):
        frames.append(Frame(index, (base + 11) * MS, (base + 13) * MS, (base + 14) * MS,
                            (base + 15) * MS, 0, 0, SURFACE, 854, 480, 0))
        send_return = base + (54 if index == 1 else 20)
        replies.append(((base + 16) * MS, (base + 17) * MS, send_return * MS, 24 * index - 12,
                        CALLBACK, index, 50 + index, 0))
    return frames, replies


class MesaClientTimingTest(unittest.TestCase):
    def test_reused_id_and_last_sampled_frame(self):
        frames, wire = frames_and_sync()
        sync, server = sync_summary(read_sync(ledger(b'XJ3WLSY2', SYNC_SPAN_WITH_SERIAL, wire), PID, frames), frames)
        self.assertEqual(server['requests_in_window'], 2)

        events = []
        for base, reply, done, callback_thread in zip((100, 150, 200), wire, (153, 184, 230), (44, TID, TID)):
            events.extend(((base + offset) * MS, TID, kind, SURFACE, CALLBACK if kind == REQUEST else 0,
                           int(kind == END), 0)
                          for kind, offset in zip(TIMELINE, (0, 1, 6, 7, 8, 9, 10)))
            events.append((done * MS, callback_thread, DONE, SURFACE, CALLBACK, reply[-2], 0))
        events.sort()
        spans = []
        for start, end, phase in ((120, 148, DRM), (125, 145, POLL), (150, 157, WAYLAND_DISPATCH),
                                  (151, 153, EXEC), (171, 176, EXEC)):
            # The fixture's TSC runs at 3 GHz. Exec rows carry monotonic
            # anchors, while the other calls use TSC alone as in the probe.
            a, b = start * MS, end * MS
            spans.append((a if phase == EXEC else 0, b if phase == EXEC else 0, 0, 0, 0,
                          a * 3, b * 3, TID, phase, 0, 0))
        submits = [SimpleNamespace(start=(start - 1) * MS, end=end * MS)
                   for start, end in ((151, 153), (171, 176))]
        with TemporaryDirectory() as scratch:
            client, render = Path(scratch) / 'client.bin', Path(scratch) / 'render.bin'
            client.write_bytes(ledger(CLIENT_MAGIC, RECORD, events))
            render.write_bytes(ledger(b'XJ3VREN2', SPAN, spans))
            gaps, mesa = correlate_client(client, render, PID, TID, SURFACE, frames, sync, submits)

        self.assertEqual((mesa['matched_swaps'], mesa['matching_publish_intervals']), (3, 2))
        self.assertEqual([row['callback_serial'] for row in gaps.values()], [51, 52])
        self.assertEqual(gaps[1]['server_send_return_to_client_callback_ms'], -1)
        self.assertEqual(gaps[1]['next_swap_begin_to_client_callback_ms'], 3)
        self.assertEqual(gaps[2]['next_swap_begin_to_client_callback_ms'], -16)
        self.assertEqual(gaps[1]['before_next_capture_call_overlap_ms'],
                         {'submit': 2, 'other_drm': 28, 'wayland': 7, 'poll': 20, 'union': 35})
        self.assertEqual(gaps[1]['before_next_capture_outside_observed_calls_ms'], 11)

    def test_reads_old_server_ledger_and_rejects_ambiguous_serials(self):
        frames, wire = frames_and_sync()
        v1 = read_sync(ledger(b'XJ3WLSY1', SYNC_SPAN, [row[:-2] for row in wire]), PID, frames)
        self.assertEqual([r.serial for r in v1], [0, 0, 0])
        duplicate = [wire[0], (*wire[1][:-2], wire[0][-2], 0)]
        with self.assertRaisesRegex(ValueError, 'repeated'):
            read_sync(ledger(b'XJ3WLSY2', SYNC_SPAN_WITH_SERIAL, duplicate), PID, frames)


if __name__ == '__main__':
    unittest.main()
