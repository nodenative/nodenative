// The same answer as /plain from webserver.cpp, as a reference for benchmark.sh
// usage: node benchmark_node.js CERT_FILE KEY_FILE
const fs = require('fs');
const body = 'C++ FTW\n';
const handler = (req, res) => {
  res.setHeader('Content-Length', body.length);
  res.end(body);
};

require('http').createServer(handler).listen(8081);
require('http2')
  .createSecureServer({ cert: fs.readFileSync(process.argv[2]), key: fs.readFileSync(process.argv[3]) }, handler)
  .listen(8444);
