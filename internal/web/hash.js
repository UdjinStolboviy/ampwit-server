// SHA-256 in a worker: crypto.subtle does not exist on plain http inside a home network, and it cannot read a file in pieces anyway.
const K = new Int32Array(64);
{
  const root = (n, p) => { const x = Math.pow(n, p); return ((x - Math.floor(x)) * 4294967296) | 0; };
  for (let n = 2, i = 0; i < 64; n++) {
    let prime = true;
    for (let d = 2; d * d <= n; d++) if (n % d === 0) prime = false;
    if (prime) K[i++] = root(n, 1 / 3);
  }
}
export function sha256() {
  const h = new Int32Array([0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19]);
  const w = new Int32Array(64), rest = new Uint8Array(64);
  let held = 0, total = 0;
  const block = (b, o) => {
    for (let i = 0; i < 16; i++, o += 4) w[i] = (b[o] << 24) | (b[o + 1] << 16) | (b[o + 2] << 8) | b[o + 3];
    for (let i = 16; i < 64; i++) {
      const x = w[i - 15], y = w[i - 2];
      w[i] = (w[i - 16] + w[i - 7] + (((x >>> 7) | (x << 25)) ^ ((x >>> 18) | (x << 14)) ^ (x >>> 3)) + (((y >>> 17) | (y << 15)) ^ ((y >>> 19) | (y << 13)) ^ (y >>> 10))) | 0;
    }
    let a = h[0], c1 = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], z = h[7];
    for (let i = 0; i < 64; i++) {
      const s = (z + (((e >>> 6) | (e << 26)) ^ ((e >>> 11) | (e << 21)) ^ ((e >>> 25) | (e << 7))) + ((e & f) ^ (~e & g)) + K[i] + w[i]) | 0;
      const m = ((((a >>> 2) | (a << 30)) ^ ((a >>> 13) | (a << 19)) ^ ((a >>> 22) | (a << 10))) + ((a & c1) ^ (a & c) ^ (c1 & c))) | 0;
      z = g; g = f; f = e; e = (d + s) | 0; d = c; c = c1; c1 = a; a = (s + m) | 0;
    }
    h[0] += a; h[1] += c1; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += z;
  };
  return {
    add(b) {
      total += b.length;
      let i = 0;
      if (held) {
        i = Math.min(64 - held, b.length);
        rest.set(b.subarray(0, i), held);
        held += i;
        if (held < 64) return;
        block(rest, 0);
        held = 0;
      }
      for (; i + 64 <= b.length; i += 64) block(b, i);
      rest.set(b.subarray(i));
      held = b.length - i;
    },
    hex() {
      const tail = new Uint8Array(held < 56 ? 64 : 128), v = new DataView(tail.buffer);
      tail.set(rest.subarray(0, held));
      tail[held] = 128;
      v.setUint32(tail.length - 8, Math.floor(total / 536870912));
      v.setUint32(tail.length - 4, total << 3);
      for (let i = 0; i < tail.length; i += 64) block(tail, i);
      return [...h].map((x) => (x >>> 0).toString(16).padStart(8, "0")).join("");
    },
  };
}
if (typeof WorkerGlobalScope !== "undefined" && self instanceof WorkerGlobalScope) {
  self.onmessage = async ({ data: { id, file } }) => {
    try {
      const s = sha256();
      for (let at = 0; at < file.size; at += 4 << 20) s.add(new Uint8Array(await file.slice(at, at + (4 << 20)).arrayBuffer()));
      self.postMessage({ id, sha: s.hex() });
    } catch {
      self.postMessage({ id, sha: "" });
    }
  };
}
