#!/usr/bin/env python3
"""Exercise the ISO skill's injected Python API without network access."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'src/python'))
import iimagent_skills


class IsoSkillPythonTests(unittest.TestCase):
    def test_discovery_and_invocation_use_the_supplied_transport(self):
        calls = []
        def dispatch(method, params):
            calls.append((method, params))
            return {'observed': method}
        self.assertEqual(iimagent_skills.list_skills(dispatch, 's1'), {'observed': 'agent.skills.list'})
        self.assertEqual(iimagent_skills.find_iso(dispatch, 's1', 'Debian 13 arm64'), {'observed': 'agent.run'})
        self.assertEqual(calls, [
            ('agent.skills.list', {'session_id': 's1'}),
            ('agent.run', {'session_id': 's1', 'skill': 'find-iso', 'skill_arguments': 'Debian 13 arm64'}),
        ])

    def test_transport_failures_remain_visible(self):
        def fail(_method, _params):
            raise RuntimeError('transport denied')
        with self.assertRaisesRegex(RuntimeError, 'transport denied'):
            iimagent_skills.find_iso(fail, 's1', 'Windows x64')
        with self.assertRaises(ValueError):
            iimagent_skills.list_skills(fail, '')
        with self.assertRaises(TypeError):
            iimagent_skills.find_iso(fail, 's1', None)


if __name__ == '__main__':
    unittest.main()
