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


def element(number, *children, name='', bounds=(0, 0, 1, 1)):
    return {'id': number, 'name': name, 'children': list(children), 'bounds': list(bounds)}


class PartialTreesTest(unittest.TestCase):
    def setUp(self):
        self.trees = {}
        self.take(True, {'id': 'page', 'generation': '1', 'root': 1, 'focus': 0,
                         'nodes': [element(1, 2, 3), element(2), element(3, 4), element(4)]})

    def take(self, snapshot, *trees, removed=()):
        change = {'snapshot': snapshot, 'removed': list(removed), 'trees': list(trees)}
        probe.take_update(self.trees, change)
        return change

    def partial(self, nodes=(), removed=(), moved=(), **fields):
        return self.take(False, {'id': 'page', 'generation': '1', 'root': 1, 'focus': 0, 'partial': True,
                                 'nodes': list(nodes), 'removed_nodes': list(removed), 'moved': list(moved), **fields})

    def test_a_partial_tree_changes_the_copy(self):
        change = self.partial([element(1, 3, 5), element(5, name='new')], [2], [4, 5, 6, 7, 8], focus=5)
        expected = {'id': 'page', 'generation': '1', 'root': 1, 'focus': 5, 'nodes': [
            element(1, 3, 5), element(3, 4), element(4, bounds=(5, 6, 7, 8)), element(5, name='new')]}
        self.assertEqual(self.trees, {'page': expected})
        self.assertEqual(change['trees'], [expected])
        self.assertEqual(change['sent'][0]['removed_nodes'], [2])

    def test_what_does_not_fit_is_seen(self):
        for wrong in ({'removed': [9]}, {'removed': [2]}, {'moved': [9, 1, 1, 1, 1]}, {'nodes': [element(9)]},
                      {'moved': [2, 1, 1]}, {'generation': '2'}):
            with self.subTest(wrong), self.assertRaises((AssertionError, KeyError, ValueError)):
                self.partial(**wrong)


if __name__ == '__main__':
    unittest.main()
