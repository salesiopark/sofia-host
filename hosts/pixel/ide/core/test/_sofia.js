'use strict';
// Where the other folders of the Sofia workspace are, for the tests of this host (they need ide-core's files: the run core, the page
// guard, the completion). The host itself does not know them: only these tests do, and the places can be given:
//   SOFIA_WORKSPACE_DIR   the folder that holds ide-core/ and sofia-script/   (default: three folders above the host, sofia-host/hosts/pixel -> Sofia)
//   SOFIA_IDE_CORE_DIR    the folder of ide-core                            (default: <workspace>/ide-core)
const path = require('path');

const HOST_ROOT = path.resolve(__dirname, '..', '..', '..');
const SOFIA = process.env.SOFIA_WORKSPACE_DIR ? path.resolve(process.env.SOFIA_WORKSPACE_DIR) : path.resolve(HOST_ROOT, '..', '..', '..');
const CORE_ROOT = process.env.SOFIA_IDE_CORE_DIR ? path.resolve(process.env.SOFIA_IDE_CORE_DIR) : path.join(SOFIA, 'ide-core');

// a file of ide-core, required (the one module a file has once: the same run core the plugin gets as ctx.core)
const fromCore = (rel) => require(path.join(CORE_ROOT, ...String(rel).split('/')));

module.exports = { HOST_ROOT, SOFIA, CORE_ROOT, fromCore };
