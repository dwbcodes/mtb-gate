import assert from "node:assert/strict";
import { createHash, generateKeyPairSync, verify } from "node:crypto";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";

test("OTA package signs the ESP32-C3 image digest and exact length", () => {
  const directory = mkdtempSync(join(tmpdir(), "mtb-gate-ota-"));
  try {
    const { privateKey, publicKey } = generateKeyPairSync("ec", { namedCurve: "prime256v1" });
    const keyPath = join(directory, "private.pem");
    const imagePath = join(directory, "firmware.bin");
    const outputPath = join(directory, "firmware.mtb");
    const image = Buffer.alloc(1024, 0x42);
    image[0] = 0xe9;
    image.writeUInt16LE(5, 12);
    writeFileSync(keyPath, privateKey.export({ type: "pkcs8", format: "pem" }), { mode: 0o600 });
    writeFileSync(imagePath, image);

    const output = execFileSync(process.execPath, ["scripts/package-ota.mjs", keyPath, imagePath, outputPath], {
      encoding: "utf8",
    });
    const keyCoordinates = publicKey.export({ format: "jwk" });
    const keyHex = "04" + Buffer.from(keyCoordinates.x!, "base64url").toString("hex")
      + Buffer.from(keyCoordinates.y!, "base64url").toString("hex");
    assert.ok(output.includes("ota trust " + keyHex));

    const bundle = readFileSync(outputPath);
    const metadata = bundle.subarray(0, 44);
    const signature = bundle.subarray(44, 108);
    const payload = bundle.subarray(108);
    assert.equal(metadata.subarray(0, 8).toString(), "MTBOTA01");
    assert.equal(metadata.readUInt32LE(8), payload.length);
    assert.deepEqual(payload, image);
    assert.deepEqual(createHash("sha256").update(payload).digest(), metadata.subarray(12));
    assert.ok(verify("sha256", metadata, { key: publicKey, dsaEncoding: "ieee-p1363" }, signature));
    metadata[8] ^= 1;
    assert.equal(verify("sha256", metadata, { key: publicKey, dsaEncoding: "ieee-p1363" }, signature), false);
  } finally {
    rmSync(directory, { recursive: true, force: true });
  }
});
