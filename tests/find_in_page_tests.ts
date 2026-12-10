import assert from 'node:assert/strict';
import { test } from 'node:test';
import { FLASH_DURATION, findSpans, flashLevel, pickSpan } from '../web/find-in-page.ts';

test('find matches every occurrence without overlap, ignoring case', () => {
  assert.deepEqual(findSpans('Lamp, lamp and LAMP', 'lamp').map(span => span.start), [0, 6, 15]);
  assert.deepEqual(findSpans('aaaa', 'aa').map(span => span.start), [0, 2]);
  assert.deepEqual(findSpans('灯笼与灯', '灯'), [{ start: 0, end: 1 }, { start: 3, end: 4 }]);
  assert.deepEqual(findSpans('text', ''), []);
});

test('offsets stay exact when lower-casing would change the text length', () => {
  // "İ" lower-cases to two code units; matching falls back to the exact text.
  const text = 'İstanbul and Ankara';
  assert.deepEqual(findSpans(text, 'Ankara'), [{ start: 13, end: 19 }]);
});

test('a book-wide result lands on its own match, not the chapter\'s first', () => {
  // The rendered chapter has no block newlines and different spacing from the engine's text.
  const text = '第一段里有一盏灯。第二段，窗边又一盏灯亮着。第三段最后一盏灯。';
  const spans = findSpans(text, '灯');
  assert.equal(spans.length, 3);
  assert.equal(pickSpan(text, spans, { query: '灯', occurrence: 1, before: '第一段里有一盏灯。\n第二段， 窗边又一盏' }), 1);
  assert.equal(pickSpan(text, spans, { query: '灯', occurrence: 2, before: '第三段最后一盏' }), 2);
});

test('without context the occurrence index decides, clamped to the matches found', () => {
  const text = 'x a x b x';
  const spans = findSpans(text, 'x');
  assert.equal(pickSpan(text, spans, { query: 'x', occurrence: 1 }), 1);
  assert.equal(pickSpan(text, spans, { query: 'x', occurrence: 9 }), 2);
  assert.equal(pickSpan(text, [], { query: 'x' }), -1);
});

test('the flash pulses, settles and fades out', () => {
  assert.equal(flashLevel(0), 0);
  assert.equal(flashLevel(500), 1);
  assert.ok(flashLevel(1100) < .5, 'first dip');
  assert.equal(flashLevel(1700), 1);
  assert.equal(flashLevel(2900), 1, 'third breath');
  assert.ok(flashLevel(4000) > .75, 'held steady');
  // Slow enough to read as breathing, not blinking: rising to the first peak takes half a second.
  assert.ok(flashLevel(250) > .4 && flashLevel(250) < .6);
  assert.equal(flashLevel(FLASH_DURATION), 0);
  assert.equal(flashLevel(FLASH_DURATION + 100), 0);
});
