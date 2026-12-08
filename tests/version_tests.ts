import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import { APP_VERSION } from '../web/version.ts';

test('the About page shows the version the build and package carry', () => {
  const pkg = JSON.parse(readFileSync(new URL('../package.json', import.meta.url), 'utf8')) as { version: string };
  const cmake = readFileSync(new URL('../CMakeLists.txt', import.meta.url), 'utf8').match(/project\(dr_reader VERSION ([\d.]+)/)?.[1];
  assert.equal(APP_VERSION, pkg.version);
  assert.equal(APP_VERSION, cmake);
});
