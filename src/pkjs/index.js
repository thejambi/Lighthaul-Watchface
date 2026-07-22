// Clay is vendored (src/pkjs/clay.js) rather than pulled from npm: the
// pebble-clay package's manifest predates the flint/gabbro platforms and
// fails the build's platform check, but the bundle itself is plain JS.
var Clay = require('./clay');
var clayConfig = require('./config');
var clay = new Clay(clayConfig);
