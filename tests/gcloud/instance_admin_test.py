#
# Copyright 2020 Google LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

"""Tests for Cloud Spanner InstanceAdmin api."""

import json

from tests.gcloud import emulator


class GCloudInstanceAdminTest(emulator.TestCase):

  def testListsInstanceConfigs(self):
    self.assertEqual(
        # TODO: Consider adding column freeInstanceAvailability.
        self.RunGCloud('spanner', 'instance-configs', 'list', '--format',
                       'table(name, displayName)'),
        self.JoinLines('NAME             DISPLAY_NAME',
                       'emulator-config  Emulator Instance Config'))

  def testDescribeInstanceConfigs(self):
    record = json.loads(
        self.RunGCloud('spanner', 'instance-configs', 'describe',
                       'emulator-config', '--format=json'))
    self.assertEqual(record['displayName'], 'Emulator Instance Config')
    self.assertEqual(record['name'],
                     'projects/test-project/instanceConfigs/emulator-config')

  def testListsEmptyInstances(self):
    self.assertEqual(
        self.RunGCloud('spanner', 'instances', 'list'), self.JoinLines(''))

  def testCreateInstance(self):
    self.assertEqual(
        self.RunGCloud('spanner', 'instances', 'create', 'test-instance',
                       '--config=emulator-config',
                       '--description=Test Instance', '--nodes', '3'),
        self.JoinLines(''))

  def testListInstances(self):
    self.RunGCloud('spanner', 'instances', 'create', 'test-instance',
                   '--config=emulator-config', '--description=Test Instance',
                   '--nodes', '3')

    self.assertEqual(
        self.RunGCloud(
            # TODO: Consider adding column instanceType.
            'spanner',
            'instances',
            'list',
            '--format',
            'table(name, displayName, config, nodeCount, processingUnits, state)'
        ),
        self.JoinLines(
            'NAME           DISPLAY_NAME   CONFIG           NODE_COUNT  PROCESSING_UNITS  STATE',
            'test-instance  Test Instance  emulator-config  3           3000              READY'
        ))

  def testDescribeInstance(self):
    self.RunGCloud('spanner', 'instances', 'create', 'test-instance',
                   '--config=emulator-config', '--description=Test Instance',
                   '--nodes', '3')
    record = json.loads(
        self.RunGCloud('spanner', 'instances', 'describe', 'test-instance',
                       '--format=json'))
    self.assertInstanceMetadata(
        record, 'projects/test-project/instances/test-instance',
        'Test Instance', 3)
    self.assertEqual(int(record['processingUnits']), 3000)

  def assertInstanceMetadata(self, record, name, display_name, node_count):
    self.assertEqual(record['config'],
                     'projects/test-project/instanceConfigs/emulator-config')
    self.assertEqual(record['name'], name)
    self.assertEqual(record['displayName'], display_name)
    self.assertEqual(int(record['nodeCount']), node_count)
    self.assertEqual(record['state'], 'READY')
    timestamp = r'^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{1,9})?Z$'
    for field in ('createTime', 'updateTime'):
      self.assertRegex(record[field], timestamp)

  def testDeleteInstance(self):
    self.RunGCloud('spanner', 'instances', 'create', 'test-instance',
                   '--config=emulator-config', '--description=Test Instance',
                   '--nodes', '3')

    # use --quiet to disable the interactive command prompt.
    self.assertEqual(
        self.RunGCloud('spanner', 'instances', 'delete', 'test-instance',
                       '--quiet'), self.JoinLines(''))

  def testCreateInstancePartition(self):
    self.RunGCloud(
        'spanner',
        'instances',
        'create',
        'test-instance',
        '--config=emulator-config',
        '--description=Test Instance',
        '--nodes',
        '3',
    )
    self.assertEqual(
        self.RunGCloud(
            'spanner',
            'instance-partitions',
            'create',
            'test-partition',
            '--instance=test-instance',
            '--config=emulator-config',
            '--description=Test Partition',
            '--nodes',
            '1',
        ),
        self.JoinLines(''),
    )

  def testListInstancePartitions(self):
    self.RunGCloud(
        'spanner',
        'instances',
        'create',
        'test-instance',
        '--config=emulator-config',
        '--description=Test Instance',
        '--nodes',
        '3',
    )
    self.RunGCloud(
        'spanner',
        'instance-partitions',
        'create',
        'test-partition',
        '--instance=test-instance',
        '--config=emulator-config',
        '--description=Test Partition',
        '--nodes',
        '1',
    )

    self.assertEqual(
        self.RunGCloud(
            'spanner',
            'instance-partitions',
            'list',
            '--instance=test-instance',
            '--format',
            'table(name, displayName, config, nodeCount, state)',
        ),
        self.JoinLines(
            'NAME            DISPLAY_NAME    CONFIG           NODE_COUNT'
            '  STATE',
            'test-partition  Test Partition  emulator-config  1          '
            ' READY',
        ),
    )

  def testDescribeInstancePartition(self):
    self.RunGCloud(
        'spanner',
        'instances',
        'create',
        'test-instance',
        '--config=emulator-config',
        '--description=Test Instance',
        '--nodes',
        '3',
    )
    self.RunGCloud(
        'spanner',
        'instance-partitions',
        'create',
        'test-partition',
        '--instance=test-instance',
        '--config=emulator-config',
        '--description=Test Partition',
        '--nodes',
        '1',
    )
    record = json.loads(
        self.RunGCloud('spanner', 'instance-partitions', 'describe',
                       'test-partition', '--instance=test-instance',
                       '--format=json'))
    self.assertInstanceMetadata(
        record,
        'projects/test-project/instances/test-instance/instancePartitions/'
        'test-partition', 'Test Partition', 1)

  def testDeleteInstancePartition(self):
    self.RunGCloud(
        'spanner',
        'instances',
        'create',
        'test-instance',
        '--config=emulator-config',
        '--description=Test Instance',
        '--nodes',
        '3',
    )
    self.RunGCloud(
        'spanner',
        'instance-partitions',
        'create',
        'test-partition',
        '--instance=test-instance',
        '--config=emulator-config',
        '--description=Test Partition',
        '--nodes',
        '1',
    )

    self.assertEqual(
        self.RunGCloud(
            'spanner',
            'instance-partitions',
            'delete',
            'test-partition',
            '--instance=test-instance',
            '--quiet',
        ),
        self.JoinLines(''),
    )


if __name__ == '__main__':
  emulator.RunTests()
