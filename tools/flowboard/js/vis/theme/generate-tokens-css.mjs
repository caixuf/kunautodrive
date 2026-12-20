/** generate-tokens-css.mjs — 从 tokens.js（唯一真相源）生成
 * css/tokens.generated.css。改 token 后跑：
 *   node tools/flowboard/js/vis/theme/generate-tokens-css.mjs
 * 忘记生成会被 tests/flowboard_shell.test.mjs 逐字比对拦下。 */
import { writeFileSync } from 'node:fs';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { cssVariables } from './tokens.js';

const out = resolve(dirname(fileURLToPath(import.meta.url)), '../../../css/tokens.generated.css');
writeFileSync(out, cssVariables());
console.log('wrote', out);
