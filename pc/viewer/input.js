// Thu thao tác chuột / bàn phím / cảm ứng và gửi tới Host qua DataChannel.
// - Chuột (PC): tọa độ tuyệt đối, con trỏ vẽ bằng CSS cursor nên không có độ trễ.
// - Cảm ứng: chế độ "touchpad" (mặc định) hoặc "chạm trực tiếp"; con trỏ vẽ cục bộ.
import * as P from './proto.js';
import { CODE_TO_SCANCODE, SC, charToScancode } from './keymap.js';

const TAP_MS = 350;
const TAP_SLOP = 10;
const LONG_PRESS_MS = 450;
const TOUCHPAD_SENS = 1.4;
const SCROLL_K = 3;
const MAX_ZOOM = 5;
const SENTINEL_CHAR = '​';
const SENTINEL = SENTINEL_CHAR.repeat(16);

const clamp = (v, a, b) => Math.max(a, Math.min(b, v));
const clamp01 = (v) => clamp(v, 0, 1);
const dist = (a, b) => Math.hypot(a.x - b.x, a.y - b.y);
const mid = (a, b) => ({ x: (a.x + b.x) / 2, y: (a.y + b.y) / 2 });

export class InputController {
  constructor({ stage, layer, video, cursor, keyboardInput }) {
    this.stage = stage;
    this.layer = layer;
    this.video = video;
    this.cursorEl = cursor;
    this.kbd = keyboardInput;

    this.motion = null;
    this.events = null;
    this.active = false;
    this.mode = 'touchpad';
    this.zoom = { s: 1, tx: 0, ty: 0 };
    this.desktop = { w: 0, h: 0 };
    this.cursor = { x: 0.5, y: 0.5, visible: true, url: null, w: 0, h: 0, hotX: 0, hotY: 0 };
    this.lastCursorSeq = null;
    this.lastLocalMove = 0;
    this.showTouchCursor = false;

    this.mouseButtons = 0;
    this.keysDown = new Set();
    this.sticky = new Set();
    this.touches = new Map();
    this.gesture = null;
    this.longTimer = 0;
    this.wheelAcc = { x: 0, y: 0 };
    this.prevText = SENTINEL;

    this.onStickyChange = null;
    this.bound = [];
  }

  // ---------- vòng đời ----------

  attach({ motion, events }) {
    this.motion = motion;
    this.events = events;
    if (this.active) return;
    this.active = true;
    const on = (target, type, fn, opts) => {
      const h = fn.bind(this);
      target.addEventListener(type, h, opts);
      this.bound.push(() => target.removeEventListener(type, h, opts));
    };
    on(this.stage, 'pointerdown', this.onPointerDown, { passive: false });
    on(this.stage, 'pointermove', this.onPointerMove, { passive: false });
    on(this.stage, 'pointerup', this.onPointerUp, { passive: false });
    on(this.stage, 'pointercancel', this.onPointerUp, { passive: false });
    on(this.stage, 'wheel', this.onWheel, { passive: false });
    on(this.stage, 'contextmenu', (e) => e.preventDefault());
    on(window, 'keydown', this.onKeyDown);
    on(window, 'keyup', this.onKeyUp);
    on(window, 'blur', this.releaseAll);
    on(document, 'visibilitychange', () => { if (document.hidden) this.releaseAll(); });
    on(window, 'resize', () => { this.applyZoom(); this.placeCursor(); });
    on(this.kbd, 'input', (e) => { if (!e.isComposing) this.diffKeyboard(); });
    on(this.kbd, 'compositionend', this.diffKeyboard);
    this.resetKeyboard();
  }

  detach() {
    this.releaseAll();
    this.sticky.clear();
    if (this.onStickyChange) this.onStickyChange(new Set());
    this.bound.forEach((off) => off());
    this.bound = [];
    this.active = false;
    this.motion = this.events = null;
  }

  setMode(mode) {
    this.mode = mode;
    this.showTouchCursor = mode === 'touchpad' && this.showTouchCursor;
    this.placeCursor();
  }

  setDisplay(w, h) {
    this.desktop = { w, h };
    this.placeCursor();
  }

  resetZoom() {
    this.zoom = { s: 1, tx: 0, ty: 0 };
    this.applyZoom();
    this.placeCursor();
  }

  // ---------- gửi ----------

  sendMotion(buf) {
    this.lastMotion = buf;
    if (this.motion && this.motion.readyState === 'open') this.motion.send(buf);
  }

  sendEvent(buf) {
    if (!this.events || this.events.readyState !== 'open') return;
    // Kênh motion không đảm bảo thứ tự/độ tin cậy: trước mỗi nút chuột, gửi lại vị trí mới nhất qua
    // kênh tin cậy để click luôn rơi đúng chỗ (host bỏ qua nếu vị trí đó đã được áp dụng).
    if (this.lastMotion && new Uint8Array(buf)[0] === P.T.MouseButton) this.events.send(this.lastMotion);
    this.events.send(buf);
  }

  click(button) {
    this.sendEvent(P.mouseButton(button, true));
    this.sendEvent(P.mouseButton(button, false));
  }

  tapKey(sc) {
    this.sendEvent(P.key(sc, true));
    this.sendEvent(P.key(sc, false));
  }

  releaseAll() {
    this.keysDown.clear();
    this.mouseButtons = 0;
    if (this.gesture && this.gesture.dragging) this.gesture.dragging = false;
    this.sendEvent(P.releaseAll());
  }

  // ---------- hình học ----------

  // Vùng video thực sự hiển thị (object-fit: contain) trên màn hình, đã gồm zoom.
  contentRect() {
    const r = this.video.getBoundingClientRect();
    return fitRect(r.left, r.top, r.width, r.height, this.video);
  }

  // Cùng vùng đó nhưng theo tọa độ cục bộ của layer (chưa zoom).
  localContentRect() {
    return fitRect(0, 0, this.video.offsetWidth, this.video.offsetHeight, this.video);
  }

  toNorm(clientX, clientY) {
    const c = this.contentRect();
    return { x: clamp01((clientX - c.left) / c.width), y: clamp01((clientY - c.top) / c.height) };
  }

  applyZoom() {
    const z = this.zoom;
    const W = this.stage.clientWidth, H = this.stage.clientHeight;
    z.s = clamp(z.s, 1, MAX_ZOOM);
    z.tx = clamp(z.tx, W - W * z.s, 0);
    z.ty = clamp(z.ty, H - H * z.s, 0);
    this.layer.style.transform = `translate(${z.tx}px, ${z.ty}px) scale(${z.s})`;
  }

  // Khi đang zoom ở chế độ touchpad, tự kéo khung nhìn theo con trỏ.
  followCursor() {
    if (this.zoom.s <= 1.01) return;
    const sr = this.stage.getBoundingClientRect();
    const c = this.contentRect();
    const cx = c.left + this.cursor.x * c.width - sr.left;
    const cy = c.top + this.cursor.y * c.height - sr.top;
    const m = 48;
    if (cx < m) this.zoom.tx += m - cx;
    if (cx > sr.width - m) this.zoom.tx -= cx - (sr.width - m);
    if (cy < m) this.zoom.ty += m - cy;
    if (cy > sr.height - m) this.zoom.ty -= cy - (sr.height - m);
    this.applyZoom();
  }

  // ---------- con trỏ ----------

  setCursorShape(m) {
    const canvas = document.createElement('canvas');
    canvas.width = m.w;
    canvas.height = m.h;
    canvas.getContext('2d').putImageData(new ImageData(new Uint8ClampedArray(m.rgba), m.w, m.h), 0, 0);
    Object.assign(this.cursor, { url: canvas.toDataURL(), w: m.w, h: m.h, hotX: m.hotX, hotY: m.hotY });
    this.cursorEl.style.backgroundImage = `url(${this.cursor.url})`;
    this.updateCssCursor();
    this.placeCursor();
  }

  onCursorPos(m) {
    if (this.lastCursorSeq !== null && !P.seqNewer(m.seq, this.lastCursorSeq)) return;
    this.lastCursorSeq = m.seq;
    const visibilityChanged = this.cursor.visible !== m.visible;
    this.cursor.visible = m.visible;
    // Không ghi đè vị trí con trỏ cục bộ khi người dùng đang kéo trên màn hình cảm ứng.
    if (this.touches.size === 0 && performance.now() - this.lastLocalMove > 300) {
      this.cursor.x = m.x;
      this.cursor.y = m.y;
    }
    if (visibilityChanged) this.updateCssCursor();
    this.placeCursor();
  }

  updateCssCursor() {
    const c = this.cursor;
    if (!c.visible) this.stage.style.cursor = 'none';
    else if (c.url && c.w <= 128 && c.h <= 128) this.stage.style.cursor = `url(${c.url}) ${c.hotX} ${c.hotY}, default`;
    else this.stage.style.cursor = 'default';
  }

  placeCursor() {
    const el = this.cursorEl;
    const c = this.cursor;
    if (!this.showTouchCursor || !c.visible || !c.url) {
      el.style.display = 'none';
      return;
    }
    const L = this.localContentRect();
    const srcW = this.desktop.w || this.video.videoWidth || L.width;
    const k = Math.max(0.6, L.width / srcW);
    el.style.display = 'block';
    el.style.width = `${c.w * k}px`;
    el.style.height = `${c.h * k}px`;
    el.style.transform = `translate(${L.left + c.x * L.width - c.hotX * k}px, ${L.top + c.y * L.height - c.hotY * k}px)`;
  }

  // ---------- chuột ----------

  onPointerDown(e) {
    if (e.pointerType === 'touch') return this.touchDown(e);
    e.preventDefault();
    this.showTouchCursor = false;
    this.placeCursor();
    this.stage.setPointerCapture(e.pointerId);
    this.mouseMove(e);
    this.syncButtons(e.buttons);
  }

  onPointerMove(e) {
    if (e.pointerType === 'touch') return this.touchMove(e);
    this.mouseMove(e);
    this.syncButtons(e.buttons);
  }

  onPointerUp(e) {
    if (e.pointerType === 'touch') return this.touchUp(e);
    this.syncButtons(e.buttons);
  }

  mouseMove(e) {
    const n = this.toNorm(e.clientX, e.clientY);
    this.sendMotion(P.mouseAbs(n.x, n.y));
  }

  // e.buttons: bit0 trái, bit1 phải, bit2 giữa, bit3 X1, bit4 X2 — trùng thứ tự với giao thức.
  syncButtons(buttons) {
    const changed = buttons ^ this.mouseButtons;
    for (let i = 0; i < 5; i++) {
      if (changed & (1 << i)) this.sendEvent(P.mouseButton(i, (buttons & (1 << i)) !== 0));
    }
    this.mouseButtons = buttons;
  }

  onWheel(e) {
    e.preventDefault();
    let k = 1.2;
    if (e.deltaMode === 1) k = 40;
    else if (e.deltaMode === 2) k = 800;
    this.wheelAcc.x += e.deltaX * k;
    this.wheelAcc.y += -e.deltaY * k;
    this.flushWheel();
  }

  flushWheel() {
    const wx = Math.trunc(this.wheelAcc.x), wy = Math.trunc(this.wheelAcc.y);
    if (!wx && !wy) return;
    this.wheelAcc.x -= wx;
    this.wheelAcc.y -= wy;
    this.sendEvent(P.mouseWheel(wx, wy));
  }

  // ---------- cảm ứng ----------

  touchDown(e) {
    e.preventDefault();
    this.stage.setPointerCapture(e.pointerId);
    this.showTouchCursor = this.mode === 'touchpad';
    const t = { x: e.clientX, y: e.clientY, sx: e.clientX, sy: e.clientY };
    this.touches.set(e.pointerId, t);
    const n = this.touches.size;

    if (n === 1) {
      this.gesture = { kind: 'one', t0: performance.now(), moved: false, max: 1, dragging: false, longFired: false };
      clearTimeout(this.longTimer);
      this.longTimer = setTimeout(() => this.onLongPress(), LONG_PRESS_MS);
      if (this.mode === 'direct') {
        const p = this.toNorm(t.x, t.y);
        this.cursor.x = p.x;
        this.cursor.y = p.y;
        this.lastLocalMove = performance.now();
        this.sendMotion(P.mouseAbs(p.x, p.y));
      }
    } else if (n === 2) {
      clearTimeout(this.longTimer);
      const prev = this.gesture;
      if (prev && prev.dragging) this.sendEvent(P.mouseButton(P.Button.Left, false));
      const [a, b] = [...this.touches.values()];
      this.gesture = {
        kind: 'two', t0: prev ? prev.t0 : performance.now(), moved: false, max: 2, mode: null,
        d0: dist(a, b), m0: mid(a, b), lastMid: mid(a, b),
        s0: this.zoom.s, tx0: this.zoom.tx, ty0: this.zoom.ty,
      };
    } else if (this.gesture) {
      this.gesture.max = Math.max(this.gesture.max, n);
    }
    this.placeCursor();
  }

  touchMove(e) {
    const t = this.touches.get(e.pointerId);
    if (!t) return;
    e.preventDefault();
    const px = t.x, py = t.y;
    t.x = e.clientX;
    t.y = e.clientY;
    const g = this.gesture;
    if (!g) return;

    if (g.kind === 'one' && this.touches.size === 1) {
      if (!g.moved && Math.hypot(t.x - t.sx, t.y - t.sy) > TAP_SLOP) {
        g.moved = true;
        clearTimeout(this.longTimer);
      }
      if (this.mode === 'touchpad') {
        const c = this.contentRect();
        const dx = t.x - px, dy = t.y - py;
        const accel = 1 + Math.min(Math.hypot(dx, dy) / 12, 1.5);
        this.cursor.x = clamp01(this.cursor.x + (dx * TOUCHPAD_SENS * accel) / c.width);
        this.cursor.y = clamp01(this.cursor.y + (dy * TOUCHPAD_SENS * accel) / c.height);
        this.lastLocalMove = performance.now();
        this.sendMotion(P.mouseAbs(this.cursor.x, this.cursor.y));
        this.placeCursor();
        this.followCursor();
      } else if (g.moved) {
        const p = this.toNorm(t.x, t.y);
        if (!g.dragging) {
          g.dragging = true;
          this.sendEvent(P.mouseButton(P.Button.Left, true));
        }
        this.cursor.x = p.x;
        this.cursor.y = p.y;
        this.lastLocalMove = performance.now();
        this.sendMotion(P.mouseAbs(p.x, p.y));
      }
      return;
    }

    if (g.kind === 'two' && this.touches.size >= 2) {
      const [a, b] = [...this.touches.values()];
      const m = mid(a, b), d = dist(a, b);
      if (!g.mode) {
        if (Math.abs(d - g.d0) > 40) g.mode = 'pinch';
        else if (Math.hypot(m.x - g.m0.x, m.y - g.m0.y) > 12) g.mode = 'scroll';
        if (g.mode) {
          g.moved = true;
          Object.assign(g, { d0: d, m0: m, s0: this.zoom.s, tx0: this.zoom.tx, ty0: this.zoom.ty });
        }
      } else if (g.mode === 'scroll') {
        this.wheelAcc.y += (m.y - g.lastMid.y) * SCROLL_K;
        this.wheelAcc.x += -(m.x - g.lastMid.x) * SCROLL_K;
        this.flushWheel();
      } else if (g.mode === 'pinch') {
        const sr = this.stage.getBoundingClientRect();
        const s = clamp((g.s0 * d) / g.d0, 1, MAX_ZOOM);
        const lx = (g.m0.x - sr.left - g.tx0) / g.s0;
        const ly = (g.m0.y - sr.top - g.ty0) / g.s0;
        this.zoom.s = s;
        this.zoom.tx = m.x - sr.left - lx * s;
        this.zoom.ty = m.y - sr.top - ly * s;
        this.applyZoom();
      }
      g.lastMid = m;
    }
  }

  touchUp(e) {
    if (!this.touches.has(e.pointerId)) return;
    this.touches.delete(e.pointerId);
    const g = this.gesture;
    if (this.touches.size > 0 || !g) return;

    clearTimeout(this.longTimer);
    const dt = performance.now() - g.t0;
    if (g.kind === 'one') {
      if (g.dragging) this.sendEvent(P.mouseButton(P.Button.Left, false));
      else if (!g.moved && !g.longFired && dt < TAP_MS) this.click(P.Button.Left);
    } else if (g.kind === 'two') {
      if (!g.moved && g.max === 2 && dt < TAP_MS) this.click(P.Button.Right);
    }
    this.gesture = null;
    this.wheelAcc = { x: 0, y: 0 };
  }

  onLongPress() {
    const g = this.gesture;
    if (!g || g.kind !== 'one' || g.moved) return;
    g.longFired = true;
    if (navigator.vibrate) navigator.vibrate(15);
    if (this.mode === 'touchpad') {
      g.dragging = true;
      this.sendEvent(P.mouseButton(P.Button.Left, true));
    } else {
      this.click(P.Button.Right);
    }
  }

  // ---------- bàn phím vật lý ----------

  onKeyDown(e) {
    if (e.target === this.kbd || isFormField(e.target)) return;
    const sc = CODE_TO_SCANCODE[e.code];
    if (sc !== undefined) {
      e.preventDefault();
      this.keysDown.add(sc);
      this.sendEvent(P.key(sc, true));
    } else if (e.key && e.key.length === 1 && !e.ctrlKey && !e.metaKey) {
      e.preventDefault();
      this.sendEvent(P.text(e.key));
    }
  }

  onKeyUp(e) {
    if (e.target === this.kbd || isFormField(e.target)) return;
    const sc = CODE_TO_SCANCODE[e.code];
    if (sc !== undefined) {
      e.preventDefault();
      this.keysDown.delete(sc);
      this.sendEvent(P.key(sc, false));
    }
  }

  // ---------- bàn phím ảo (điện thoại) ----------

  focusKeyboard() {
    this.resetKeyboard();
    this.kbd.focus({ preventScroll: true });
  }

  blurKeyboard() {
    this.kbd.blur();
  }

  resetKeyboard() {
    this.kbd.value = SENTINEL;
    this.prevText = SENTINEL;
    try { this.kbd.setSelectionRange(SENTINEL.length, SENTINEL.length); } catch { /* ignore */ }
  }

  // So sánh nội dung ô nhập trước/sau để suy ra phím xóa và ký tự mới.
  // Cách này xử lý được bộ gõ tiếng Việt và tự sửa chính tả (thay thế ký tự đã gõ).
  diffKeyboard() {
    const prev = this.prevText, cur = this.kbd.value;
    let i = 0;
    while (i < prev.length && i < cur.length && prev[i] === cur[i]) i++;
    const removed = [...prev.slice(i)].length;
    const added = cur.slice(i).split(SENTINEL_CHAR).join('');
    for (let k = 0; k < removed; k++) this.tapKey(SC.Backspace);
    if (added) this.typeText(added);
    this.prevText = cur;
    let sentinels = 0;
    while (sentinels < cur.length && cur[sentinels] === SENTINEL_CHAR) sentinels++;
    if (sentinels < 4 || cur.length > 256) this.resetKeyboard();
  }

  typeText(str) {
    let buffer = '';
    const flush = () => { if (buffer) { this.sendEvent(P.text(buffer)); buffer = ''; } };
    for (const ch of str) {
      if (ch === '\n' || ch === '\r') {
        flush();
        this.pressWithSticky(SC.Enter);
      } else if (this.sticky.size && charToScancode(ch) !== undefined) {
        flush();
        this.pressWithSticky(charToScancode(ch));
      } else {
        buffer += ch;
      }
    }
    flush();
  }

  // ---------- thanh phím đặc biệt ----------

  toggleSticky(sc) {
    if (this.sticky.has(sc)) this.sticky.delete(sc);
    else this.sticky.add(sc);
    if (this.onStickyChange) this.onStickyChange(new Set(this.sticky));
  }

  pressWithSticky(sc) {
    const mods = [...this.sticky];
    mods.forEach((m) => this.sendEvent(P.key(m, true)));
    this.tapKey(sc);
    mods.reverse().forEach((m) => this.sendEvent(P.key(m, false)));
    if (mods.length) {
      this.sticky.clear();
      if (this.onStickyChange) this.onStickyChange(new Set());
    }
  }

  sendCtrlAltDel() {
    [SC.Ctrl, SC.Alt, SC.Delete].forEach((k) => this.sendEvent(P.key(k, true)));
    [SC.Delete, SC.Alt, SC.Ctrl].forEach((k) => this.sendEvent(P.key(k, false)));
  }
}

function fitRect(left, top, width, height, video) {
  const vw = video.videoWidth || 16, vh = video.videoHeight || 9;
  const ar = vw / vh;
  let w = width, h = height;
  if (w / h > ar) w = h * ar;
  else h = w / ar;
  return { left: left + (width - w) / 2, top: top + (height - h) / 2, width: w, height: h };
}

function isFormField(el) {
  return el && (el.tagName === 'INPUT' || el.tagName === 'TEXTAREA' || el.isContentEditable);
}
