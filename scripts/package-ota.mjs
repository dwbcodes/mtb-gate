import { createHash, createPrivateKey, createPublicKey, sign } from 'node:crypto';
import { readFile, writeFile } from 'node:fs/promises';

const maxImageSize = 0x160000;
const [keyPath, imagePath = 'firmware/.pio/build/gate/firmware.bin', output = 'firmware/.pio/build/gate/firmware.mtb'] = process.argv.slice(2);
if (!keyPath || process.argv.length > 5) {
  throw new Error('Usage: node scripts/package-ota.mjs private-key.pem [firmware.bin] [firmware.mtb]');
}
const key = createPrivateKey(await readFile(keyPath));
if (key.asymmetricKeyType !== 'ec' || key.asymmetricKeyDetails.namedCurve !== 'prime256v1') {
  throw new Error('Use an ECDSA P-256 private key');
}

const image = await readFile(imagePath);
if (image.length < 288 || image.length > maxImageSize || image[0] !== 0xe9 || image.readUInt16LE(12) !== 5) {
  throw new Error('Expected an ESP32-C3 application image that fits in a gate OTA slot');
}

const preamble = Buffer.alloc(44);
preamble.write('MTBOTA01', 0);
preamble.writeUInt32LE(image.length, 8);
createHash('sha256').update(image).digest().copy(preamble, 12);
const signature = sign('sha256', preamble, { key, dsaEncoding: 'ieee-p1363' });
await writeFile(output, Buffer.concat([preamble, signature, image]));

const publicKey = createPublicKey(key).export({ format: 'jwk' });
console.log('Package: ' + output);
console.log('Provision this public key on each gate over USB:');
console.log('ota trust 04' + Buffer.from(publicKey.x, 'base64url').toString('hex') +
  Buffer.from(publicKey.y, 'base64url').toString('hex'));
