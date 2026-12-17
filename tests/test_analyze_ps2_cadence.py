"""Reject loss, false pairing and mode mixing before interpreting v21 evidence."""
import unittest

from analyze_ps2_cadence import analyze
from test_analyze_input_trace import event, report


def evidence():
    pointer = event(1, capture=1001000)
    pointer.update(irq_seq=3, irq_ns=1000000, policy=0, epoch=0)
    prefix = ''.join(f'INPUT_AB schema=1 phase={i} requested={int(i in (1,3))} ns={i*20000000000}\n'
                     for i in range(5))
    prefix += ''.join(f'GPU_CALLBACK schema=1 ns=80000000000 phase=4 requested=0 applied=0 policy={p} '
                      'fence=1 polls=2 submits=1 poll_max_ns=10 submit_max_ns=20 lost=0 invalid=0\n'
                      for p in (0, 1))
    return prefix + '''PS2_RX schema=1 report=1 first=1 last=4 produced=4 irq1=0 irq12=4 aux=4 empty=0 wrong=0 errors=0 rejected=0 packets=2 byte_gap_max_ns=0 packet_gap_max_ns=0 handler_max_ns=2000 lost=0 invalid=0 details=1
PS2_HIST report=1 policy=0 bytes=3 packets=1 unit=ns limits=1000000,10000000,30000000,60000000,100000000 byte=2,0,0,0,0,0 packet=0,0,0,0,0,0
PS2_HIST report=1 policy=1 bytes=1 packets=1 unit=ns limits=1000000,10000000,30000000,60000000,100000000 byte=0,0,0,0,0,0 packet=0,0,0,0,0,0
PS2_BYTE report=1 seq=3 irq=12 cpu=1 status=33 byte=8 phase=3 next=1 complete=1 input_seq=1 policy=0 epoch=0 begin_ns=1000000 end_ns=1002000 begin_tsc=100 end_tsc=110 vmware=0 prior_seq=2 prior_ns=999000 prior_tsc=90 prior_cpu=1 prior_policy=0 prior_epoch=0 gap_kind=1 gap_ns=1000
PS2_RX_END report=1 details=1 lost=0
''' + report(1, [pointer])


class AnalysisTests(unittest.TestCase):
    def test_consistent_evidence_keeps_full_mode_histograms_and_exact_identity(self):
        result = analyze(evidence())
        self.assertEqual(result['status'], 'PASS', result['errors'])
        self.assertTrue(result['ab_comparison_ready'])
        self.assertEqual(result['policies']['0']['aux_bytes'], 3)
        self.assertEqual(result['policies']['1']['aux_bytes'], 1)
        self.assertEqual(result['correlations'][0]['irq_to_capture_ns'], 1000)
        self.assertFalse(result['complete_log_proven'])

    def test_loss_malformed_and_incomplete_reports_cannot_support_a_comparison(self):
        valid = evidence()
        for broken in [valid.replace('lost=0', 'lost=1', 1), valid.replace('invalid=0', 'invalid=1', 1),
                       valid.replace('PS2_RX_END report=1 details=1 lost=0', ''),
                       valid.replace('bytes=3', 'bytes=4'), valid.replace('byte=2,0,0,0,0,0', 'byte=2,0'),
                       valid.replace('seq=3 irq', 'seq=9 irq'), valid + 'GRAPHICS_LOG_DROPPED records=1\n']:
            with self.subTest(broken=broken):
                result = analyze(broken)
                self.assertEqual(result['status'], 'INCOMPLETE')
                self.assertEqual(result['policies'], {})
                self.assertFalse(result['ab_comparison_ready'])

    def test_cross_cpu_mode_and_nonadjacent_byte_pairs_are_rejected(self):
        for before, after in [('prior_cpu=1', 'prior_cpu=2'), ('prior_epoch=0', 'prior_epoch=2'), ('prior_policy=0', 'prior_policy=1'),
                              ('prior_seq=2', 'prior_seq=1'), ('prior_tsc=90', 'prior_tsc=120'),
                              ('input_seq=1', 'input_seq=2')]:
            self.assertEqual(analyze(evidence().replace(before, after))['status'], 'INCOMPLETE')

    def test_keyboard_bytes_are_redacted(self):
        self.assertEqual(analyze(evidence().replace('status=33 byte=8', 'status=1 byte=8'))['status'], 'INCOMPLETE')

    def test_missing_applied_work_does_not_become_a_successful_ab_test(self):
        result = analyze(evidence().replace('policy=1 fence=1 polls=2 submits=1', 'policy=1 fence=1 polls=0 submits=0'))
        self.assertEqual(result['status'], 'PASS')
        self.assertFalse(result['ab_comparison_ready'])


if __name__ == '__main__':
    unittest.main()
