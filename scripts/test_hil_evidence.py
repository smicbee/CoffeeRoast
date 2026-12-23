import unittest
from hil_evidence import acceptance_failures, verified_stop, safe_idle

SAFE = dict(state='READY',fault='NONE',heaterOn=False,heaterPermille=0,
            fanDemandPermille=0,fanAppliedPermille=0,logActive=False,logCriticalPending=False,deviceTimeMs=100)

class EvidenceTests(unittest.TestCase):
    def clean(self) -> dict:
        return dict(completed=True, transportErrors=[],reloads=[{'passed':True},{'passed':True}],
                    finalState=SAFE.copy(),journalVerified=True)

    def test_missing_safety_fields_rejected(self):
        for field in ('fanDemandPermille','logActive','logCriticalPending'):
            with self.subTest(field=field):
                state=SAFE.copy();del state[field]
                self.assertFalse(safe_idle(state))

    def test_pending_fan_demand_rejected(self):
        self.assertFalse(safe_idle(dict(SAFE,fanDemandPermille=200)))

    def test_cleanup_failure_rejects_acceptance(self):
        r=self.clean();r['cleanup']={'verified':False,'attempts':[]}
        self.assertIn('cleanup not verified',acceptance_failures(r))

    def test_recovered_cleanup_error_rejects_acceptance(self):
        r=self.clean();r['cleanup']={'verified':True,'attempts':[{'sendError':'ACK lost'}]}
        self.assertIn('cleanup transport errors occurred',acceptance_failures(r))

    def test_page_errors_reject_acceptance(self):
        r=self.clean();r['pageErrors']=['ReferenceError']
        self.assertIn('browser JavaScript errors occurred',acceptance_failures(r))

    def test_clean(self):
        self.assertEqual(acceptance_failures(self.clean()), [])

    def test_recovered_timeout_still_fails(self):
        r=self.clean();r['transportErrors']=[{'attempt':1}]
        self.assertIn('transport errors occurred',acceptance_failures(r))

    def test_screenshot_failure_does_not_erase_reload_but_fails_visual_gate(self):
        r=self.clean();r['reloads'][0]['screenshotError']='timeout'
        self.assertEqual(len(r['reloads']),2)
        self.assertIn('visual capture incomplete',acceptance_failures(r))

    def test_ack_alone_is_not_safe(self):
        r=verified_stop(lambda:{'accepted':True},lambda:{'state':'ROASTING'},
                        attempts=1,sleep=lambda _:None)
        self.assertFalse(r['verified'])

    def test_lost_ack_can_be_confirmed_by_two_reads(self):
        calls=[]
        def send():raise TimeoutError('ACK lost')
        def read():calls.append(1);return SAFE.copy()
        r=verified_stop(send,read,sleep=lambda _:None)
        self.assertTrue(r['verified']);self.assertEqual(len(calls),2)
        self.assertEqual(r['attempts'][0]['sendError'],'ACK lost')

    def test_cleanup_has_overall_deadline(self):
        ticks=[0.0]
        def sleep(n):ticks[0]+=n
        def read():raise TimeoutError('offline')
        r=verified_stop(lambda:{'accepted':True},read,sleep=sleep,
                        clock=lambda:ticks[0],deadline_seconds=4)
        self.assertFalse(r['verified']);self.assertTrue(r['deadlineExceeded'])
        self.assertLessEqual(ticks[0],4)

    def test_reboot_between_reads_not_accepted(self):
        n=0
        def read():
            nonlocal n
            n+=1
            return dict(SAFE,deviceTimeMs=100 if n%2 else 1)
        self.assertFalse(verified_stop(lambda:{'accepted':True},read,attempts=1,sleep=lambda _:None)['verified'])

if __name__=='__main__':unittest.main()
