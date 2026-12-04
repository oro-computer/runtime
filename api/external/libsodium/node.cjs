// Node loads this file as CommonJS. A WebView imports it as an empty ES module.
if (typeof module === 'object' && globalThis.process?.versions?.node) {
  module.exports = {
    crypto: require('node:crypto'),
    fs: require('node:fs'),
    path: require('node:path'),
    process: require('node:process')
  }
}
