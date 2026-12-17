"""Reject incomplete/lost status evidence and preserve causal uncertainty."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from analyze_ps2_status import analyze

ROOT = Path(__file__).resolve().parents[1]
IDENTITY = ('PS2_ID schema=1 error=0 query_error=0 enabled=1 recovered=0 id=0 synaptics=1 '
            'before_valid=1 before=0,2,100 identify_valid=1 identify=5,71,23 '
            'modes_valid=1 modes=1,29,0 capabilities_valid=1 capabilities=128,29,3 '
            'configured_valid=1 configured=0,3,200 retries=0 keys=0 keys_lost=0 discarded_aux=0 step=40 boot_safe=1\n')
BEGIN = 'PS2_PORT_BEGIN schema=1 ns=1000 duration_ns=90000000000 workers_max=4\n'


def report(kind=2, first=1, number=1, start=10000000):
    return (f'PS2_PORT schema=1 report={number} ns={start + 80000000} first={first} last={first+19} '
            f'produced={first+19} samples=20 valid=20 empty={20 if kind == 1 else 0} '
            f'aux={20 if kind == 2 else 0} keys={20 if kind == 3 else 0} unknown=0 errors=0 '
            f'gap_max_ns=3999000 read_max_ns=1000 covered_ns=75981000 unobserved_ns={0 if number == 1 else start-86001000} invalid_clock=0 '
            'lost=0 details=1 cpu=1 irq_cpu=0 coverage_limit_ns=10000000 read_limit_ns=250000 '
            'busy=0 raced=0 same_cpu=0 costly=0 '
            f'first_ns={start} last_ns={start+76001000} prior_end_ns={start if number == 1 else 86001000} '
            f'read_total_ns=20000\n'
            f'PS2_PORT_SPAN report={number} kind={kind} first={first} last={first+19} '
            f'begin_ns={start} end_ns={start+76001000} epoch=2 irq12_reads=1 rx_seq=2 rx_ns=5000000 '
            'cpu=1 irq_cpu=0 samples=20\n'
            f'PS2_PORT_END report={number} details=1 lost=0\n')


def done(reports=1, produced=20):
    return (f'PS2_PORT_DONE schema=1 ns=90000000000 produced={produced} reports={reports} '
            f'observer_begin_ns=2000 observer_end_ns=89999999000 last_sample_ns={86001000 if reports == 1 else 1086001000}\n')


class StatusAnalysisTests(unittest.TestCase):
    def test_pending_is_irq_direction_with_exact_anchor(self):
        text = IDENTITY + BEGIN + report() + done()
        text += 'PS2_BYTE seq=2 irq=12 cpu=0 begin_ns=5000000 end_ns=5001000\n'
        result = analyze(text)
        self.assertEqual(result['status'], 'PASS', result['errors'])
        self.assertEqual(len(result['irq_correlations']), 1)
        self.assertEqual(len(result['sustained_spans']['aux_pending']), 1)
        self.assertIn('IRQ service', result['investigation_direction'])
        self.assertGreater(result['tail_unobserved_ns'], 80000000000)

    def test_empty_does_not_claim_device_cause_proved(self):
        result = analyze(IDENTITY + BEGIN + report(1) + done())
        self.assertEqual(result['status'], 'PASS', result['errors'])
        self.assertIn('do not prove', result['investigation_direction'])
        self.assertFalse(result['sustained_spans']['aux_pending'])

    def test_keyboard_pending_does_not_become_aux_evidence(self):
        result = analyze(IDENTITY + BEGIN + report(3) + done())
        self.assertEqual(result['status'], 'PASS', result['errors'])
        self.assertFalse(result['sustained_spans']['aux_pending'])
        self.assertEqual(len(result['sustained_spans']['keyboard_pending']), 1)

    def test_prefix_requires_report_end_and_does_not_claim_complete_tail(self):
        result = analyze(IDENTITY + BEGIN + report())
        self.assertEqual(result['status'], 'PARTIAL')
        self.assertFalse(result['session_complete'])
        self.assertIsNone(result['tail_unobserved_ns'])
        result = analyze(IDENTITY + BEGIN + report().split('PS2_PORT_END')[0])
        self.assertEqual(result['status'], 'FAIL')

    def test_mutations_reject_counts_identity_loss_and_truncation(self):
        text = IDENTITY + BEGIN + report() + done()
        for before, after in [
            ('samples=20 valid=20', 'samples=19 valid=20'),
            ('lost=0 details=1', 'lost=1 details=1'),
            ('unknown=0', 'unknown=1'), ('first=1 last=20', 'first=2 last=20'),
            ('end_ns=86001000', 'end_ns=860010000'), ('cpu=1 irq_cpu=0 samples', 'cpu=0 irq_cpu=0 samples'),
            ('epoch=2', 'epoch=3'), ('invalid_clock=0', 'invalid_clock=1'),
            ('keys_lost=0', 'keys_lost=1'), ('identify=5,71,23', 'identify=5,1,23'),
            ('PS2_PORT_END report=1 details=1', 'PS2_PORT_END report=1 details=0'),
            ('produced=20 reports=1 observer', 'produced=21 reports=1 observer'),
        ]:
            with self.subTest(after=after):
                self.assertIn(before, text)
                self.assertEqual(analyze(text.replace(before, after))['status'], 'FAIL')
        self.assertEqual(analyze(text + 'GRAPHICS_LOG_DROPPED bytes=1\n')['status'], 'FAIL')
        self.assertEqual(analyze(BEGIN + report() + done())['status'], 'FAIL')

    def test_report_sequence_and_completion(self):
        text = IDENTITY + BEGIN + report() + report(1, 21, 2, 1010000000) + done(2, 40)
        self.assertEqual(analyze(text)['status'], 'PASS')
        for bad in (text.replace('report=2', 'report=3'), text.replace('first=21 last=40', 'first=22 last=40'),
                    text + report(1, 41, 3, 2010000000), text + done(2, 40)):
            self.assertEqual(analyze(bad)['status'], 'FAIL')

    def test_unavailable_cannot_later_become_valid_coverage(self):
        unavailable = 'PS2_PORT_UNAVAILABLE schema=1 ns=10000000 reason=no-independent-worker\n'
        text = IDENTITY + BEGIN + unavailable
        self.assertEqual(analyze(text)['status'], 'UNAVAILABLE')
        self.assertEqual(analyze(text + report() + done())['status'], 'FAIL')

    def test_corrupt_irq_anchor_rejected(self):
        text = IDENTITY + BEGIN + report() + done()
        text += 'PS2_BYTE seq=2 irq=12 cpu=0 begin_ns=5000001 end_ns=5001000\n'
        self.assertEqual(analyze(text)['status'], 'FAIL')

    def test_cli_returns_failure_for_prefix_and_success_for_complete(self):
        with tempfile.TemporaryDirectory(prefix='xj380-status-analysis-') as temporary:
            log = Path(temporary) / 'graphics.log'
            output = Path(temporary) / 'result.json'
            log.write_text(IDENTITY + BEGIN + report())
            command = ['python3', str(ROOT / 'tests/analyze_ps2_status.py'), str(log), '--json', str(output)]
            self.assertEqual(subprocess.run(command, timeout=10).returncode, 2)
            log.write_text(log.read_text() + done())
            subprocess.run(command, check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
