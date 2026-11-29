// Mã hóa / giải mã message nhị phân trên DataChannel. Xem docs/protocol.md.
export const T = {
  MouseAbs: 0x01,
  MouseButton: 0x03,
  MouseWheel: 0x04,
  Key: 0x05,
  Text: 0x06,
  ReleaseAll: 0x07,
  CursorPos: 0x81,
  CursorShape: 0x82,
};

export const Button = { Left: 0, Right: 1, Middle: 2, X1: 3, X2: 4 };

const seqs = new Map();
const encoder = new TextEncoder();

function make(type, payloadLen) {
  const buf = new ArrayBuffer(4 + payloadLen);
  const v = new DataView(buf);
  const seq = ((seqs.get(type) || 0) + 1) & 0xffff;
  seqs.set(type, seq);
  v.setUint8(0, type);
  v.setUint8(1, 0);
  v.setUint16(2, seq, true);
  return [buf, v];
}

const u16 = (f) => Math.max(0, Math.min(65535, Math.round(f * 65535)));
const i16 = (n) => Math.max(-32768, Math.min(32767, Math.round(n)));

export function mouseAbs(nx, ny) {
  const [b, v] = make(T.MouseAbs, 4);
  v.setUint16(4, u16(nx), true);
  v.setUint16(6, u16(ny), true);
  return b;
}

export function mouseButton(button, down) {
  const [b, v] = make(T.MouseButton, 2);
  v.setUint8(4, button);
  v.setUint8(5, down ? 1 : 0);
  return b;
}

export function mouseWheel(dx, dy) {
  const [b, v] = make(T.MouseWheel, 4);
  v.setInt16(4, i16(dx), true);
  v.setInt16(6, i16(dy), true);
  return b;
}

export function key(scancode, down) {
  const [b, v] = make(T.Key, 3);
  v.setUint16(4, scancode, true);
  v.setUint8(6, down ? 1 : 0);
  return b;
}

export function text(str) {
  const bytes = encoder.encode(str);
  const [b] = make(T.Text, bytes.length);
  new Uint8Array(b, 4).set(bytes);
  return b;
}

export function releaseAll() {
  return make(T.ReleaseAll, 0)[0];
}

export function parse(buf) {
  if (!(buf instanceof ArrayBuffer) || buf.byteLength < 4) return null;
  const v = new DataView(buf);
  const type = v.getUint8(0);
  const seq = v.getUint16(2, true);
  switch (type) {
    case T.CursorPos:
      if (buf.byteLength < 9) return null;
      return {
        type, seq,
        x: v.getUint16(4, true) / 65535,
        y: v.getUint16(6, true) / 65535,
        visible: v.getUint8(8) !== 0,
      };
    case T.CursorShape: {
      if (buf.byteLength < 12) return null;
      const w = v.getUint16(4, true), h = v.getUint16(6, true);
      if (buf.byteLength < 12 + w * h * 4) return null;
      return {
        type, seq, w, h,
        hotX: v.getUint16(8, true),
        hotY: v.getUint16(10, true),
        rgba: new Uint8ClampedArray(buf, 12, w * h * 4),
      };
    }
    default:
      return { type, seq };
  }
}

// So sánh seq 16 bit có xét tràn số: true nếu a mới hơn b.
export function seqNewer(a, b) {
  return ((a - b) & 0xffff) !== 0 && ((a - b) & 0xffff) < 0x8000;
}
