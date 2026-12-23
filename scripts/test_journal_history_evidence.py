import unittest
from journal_history_evidence import journal_history_coverage
class Coverage(unittest.TestCase):
 def test_freezes_prefix_not_new_tail(self):
  frames=[{'type':'SAMPLE','deviceTimeMs':t,'temperatureC':50} for t in [1000,2000,3000]]
  history=[{'deviceTimeMs':t,'temperatureC':50} for t in [1000,2000,3100]]
  r=journal_history_coverage(frames,history,2000)
  self.assertEqual(r['checked'],2);self.assertEqual(r['missing'],[])
  self.assertEqual(journal_history_coverage(frames,history,3000)['missing'],[3000])
 def test_missing_old_sample_still_fails(self):
  self.assertEqual(journal_history_coverage([{'type':'SAMPLE','deviceTimeMs':1000,'temperatureC':50}],[],2000)['missing'],[1000])
 def test_wrong_temperature_still_fails(self):
  self.assertEqual(journal_history_coverage([{'type':'SAMPLE','deviceTimeMs':1000,'temperatureC':50}],[{'deviceTimeMs':1000,'temperatureC':49}],2000)['mismatch'],[1000])
if __name__=='__main__':unittest.main()
