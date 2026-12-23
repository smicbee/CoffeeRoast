# esp-web-tools vendoring notice

- Package: `esp-web-tools`
- Version: `10.4.0`
- Upstream: https://github.com/esphome/esp-web-tools
- Registry tarball: `https://registry.npmjs.org/esp-web-tools/-/esp-web-tools-10.4.0.tgz`
- npm SRI: `sha512-3pwkeFFm5Fj7UQo8SJNYK5RXrtNCpq6X9QoI6bMT4GBZWgrJqjn0YvM9ihG74BtMoSFYXfmDtkehuxe50PTMPQ==`
- License: Apache-2.0; full text in `LICENSE`

The complete `dist/web` bundle is vendored unchanged because `install-button.js` dynamically imports hashed sibling chunks. Update only by pinning a new exact package version and re-verifying its registry SRI.
