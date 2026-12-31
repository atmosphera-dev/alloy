# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import unittest

import guest_accessibility_probe as probe


def tree(name, *lines, text='Text'):
    return {'id': name, 'nodes': [{'id': 1, 'role': 'button', 'name': text},
                                  *({'id': line, 'role': 'inlineTextBox', 'name': ''} for line in lines)]}


def update(*trees, snapshot=False):
    return {'snapshot': snapshot, 'trees': list(trees)}


class DescriptionsTest(unittest.TestCase):
    known = [tree('page', -1, -2), tree('frame', -5)]

    def answered(self, *updates):
        return {name: len(trees) for name, trees in probe.descriptions(self.known, updates).items()}

    def test_each_answer_in_an_update_of_its_own(self):
        first = update(*self.known, snapshot=True)
        self.assertEqual(self.answered(first, update(tree('page', -7, -8)), update(tree('frame', -9))),
                         {'page': 1, 'frame': 1})

    def test_answers_that_were_joined_into_one_snapshot(self):
        self.assertEqual(self.answered(update(tree('page', -7, -8), tree('frame', -9), snapshot=True)),
                         {'page': 1, 'frame': 1})

    def test_a_snapshot_that_lists_a_frame_is_no_answer_of_it(self):
        self.assertEqual(self.answered(update(tree('page', -7, -8), tree('frame', -5), snapshot=True)), {'page': 1})

    def test_a_changed_text_is_no_answer(self):
        self.assertEqual(self.answered(update(tree('page', -1, -7))), {})

    def test_several_answers(self):
        self.assertEqual(self.answered(update(tree('frame', -6)), update(tree('frame', -6)), update(tree('frame', -7))),
                         {'frame': 2})

    def test_a_frame_that_nobody_knew(self):
        self.assertEqual(self.answered(update(tree('new', -1))), {'new': 1})


if __name__ == '__main__':
    unittest.main()
