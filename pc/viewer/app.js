// RemoteDesk web client: kết nối signaling, nhận video WebRTC, gửi điều khiển.
// Chạy trên Chrome/Edge (PC) và Safari/Chrome (iPhone, Android).
import * as P from './proto.js';
import { SC } from './keymap.js';
import { InputController } from './input.js';

const $ = (s) => document.querySelector(s);
const ui = {
  connectView: $('#connect'),
  sessionView: $('#session'),
  accountForm: $('#account-form'),
  email: $('#account-email'),
  accountPassword: $('#account-password'),
  server: $('#server'),
  loginBtn: $('#btn-login'),
  registerBtn: $('#btn-register'),
  devicesView: $('#devices-view'),
  accountLabel: $('#account-label'),
  deviceList: $('#device-list'),
  refreshDevicesBtn: $('#btn-refresh-devices'),
  pairBtn: $('#btn-pair'),
  pairCode: $('#pair-code'),
  pairCommand: $('#pair-command'),
  logoutBtn: $('#btn-logout'),
  togglePwBtn: $('#btn-toggle-pw'),
  changePwForm: $('#change-pw-form'),
  pwCurrent: $('#pw-current'),
  pwNew: $('#pw-new'),
  cancelPwBtn: $('#btn-cancel-pw'),
  devicesStatus: $('#devices-status'),
  status: $('#status'),
  stage: $('#stage'),
  layer: $('#layer'),
  video: $('#video'),
  cursor: $('#cursor'),
  stats: $('#stats'),
  toolbar: $('#toolbar'),
  keys: $('#keys'),
  kbd: $('#kbd-input'),
  fileUpload: $('#file-upload'),
  transferStatus: $('#transfer-status'),
  transferMessage: $('#transfer-message'),
  transferDownload: $('#transfer-download'),
};

const MAX_TRANSFER_BYTES = 64 * 1024 * 1024;
const MAX_CLIPBOARD_BYTES = 64 * 1024;
const FILE_CHUNK_BYTES = 32 * 1024;
const FILE_HEADER_BYTES = 36;
const BUFFERED_SEND_LIMIT = 512 * 1024;
const isTouch = matchMedia('(pointer: coarse)').matches;
const input = new InputController({
  stage: ui.stage,
  layer: ui.layer,
  video: ui.video,
  cursor: ui.cursor,
  keyboardInput: ui.kbd,
});

let ws = null;
let pc = null;
let channels = {};
let pendingCandidates = [];
let statsTimer = 0;
let pingTimer = 0;
let prevStats = null;
let dcRtt = null;
let frozenTicks = 0;
let sessionShown = false;
let transfer = null;
let downloadUrl = null;
let accountToken = '';
let accountEmail = '';
let pendingDeviceId = '';

// ---------- khởi tạo form ----------

function defaultServer() {
  if (!location.host) return 'ws://localhost:8080/ws';
  return `${location.protocol === 'https:' ? 'wss:' : 'ws:'}//${location.host}/ws`;
}

const params = new URLSearchParams(location.search);
ui.server.value = params.get('server') || load('rd.server') || defaultServer();

ui.accountForm.addEventListener('submit', (e) => {
  e.preventDefault();
  authenticateAccount('login');
});
ui.registerBtn.addEventListener('click', () => authenticateAccount('register'));
ui.refreshDevicesBtn.addEventListener('click', refreshDevices);
ui.pairBtn.addEventListener('click', createPairCode);
ui.logoutBtn.addEventListener('click', logoutAccount);
ui.togglePwBtn.addEventListener('click', () => { ui.changePwForm.hidden = !ui.changePwForm.hidden; });
ui.cancelPwBtn.addEventListener('click', () => {
  ui.changePwForm.hidden = true;
  ui.pwCurrent.value = '';
  ui.pwNew.value = '';
});
ui.changePwForm.addEventListener('submit', (e) => {
  e.preventDefault();
  changePassword();
});

const savedToken = load('rd.token');
const savedEmail = load('rd.email');
if (savedToken) {
  accountToken = savedToken;
  accountEmail = savedEmail || '';
  ui.accountLabel.textContent = accountEmail;
  ui.accountForm.hidden = true;
  ui.devicesView.hidden = false;
  refreshDevices();
}

function load(k) { try { return localStorage.getItem(k); } catch { return null; } }
function save(k, v) { try { localStorage.setItem(k, v); } catch { /* ignore */ } }

function setStatus(text, isError = false) {
  ui.status.textContent = text;
  ui.status.classList.toggle('error', isError);
}

function setDevicesStatus(text, isError = false) {
  ui.devicesStatus.textContent = text;
  ui.devicesStatus.classList.toggle('error', isError);
}

function apiBase() {
  const wsURL = new URL(ui.server.value.trim(), location.href);
  if (wsURL.protocol !== 'ws:' && wsURL.protocol !== 'wss:') {
    throw new Error('Signaling URL phải bắt đầu bằng ws:// hoặc wss://');
  }
  return `${wsURL.protocol === 'wss:' ? 'https:' : 'http:'}//${wsURL.host}`;
}

async function authenticateAccount(action) {
  const email = ui.email.value.trim();
  const password = ui.accountPassword.value;
  if (!email || password.length < 12) {
    setStatus('Nhập email và mật khẩu tài khoản tối thiểu 12 ký tự.', true);
    return;
  }
  ui.loginBtn.disabled = true;
  ui.registerBtn.disabled = true;
  setStatus(action === 'register' ? 'Đang tạo tài khoản…' : 'Đang đăng nhập…');
  try {
    const response = await fetch(`${apiBase()}/api/auth/${action}`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ email, password }),
    });
    const result = await response.json();
    if (!response.ok) {
      const messages = {
        'account-exists': 'Email này đã có tài khoản. Hãy đăng nhập.',
        'invalid-credentials': 'Email hoặc mật khẩu không hợp lệ.',
        'https-required': 'Đăng nhập cần kết nối HTTPS/WSS.',
        'rate-limited': 'Thử quá nhiều lần; vui lòng đợi rồi thử lại.',
      };
      throw new Error(messages[result.error] || `Không thể đăng nhập (${result.error || response.status})`);
    }
    accountToken = result.token;
    accountEmail = result.account.email;
    save('rd.token', accountToken);
    save('rd.email', accountEmail);
    ui.accountPassword.value = '';
    ui.accountLabel.textContent = accountEmail;
    ui.accountForm.hidden = true;
    ui.devicesView.hidden = false;
    save('rd.server', ui.server.value.trim());
    setStatus('');
    await refreshDevices();
  } catch (error) {
    setStatus(error.message || 'Không thể kết nối máy chủ.', true);
  } finally {
    ui.loginBtn.disabled = false;
    ui.registerBtn.disabled = false;
  }
}

async function accountFetch(path, method = 'GET', bodyObj = null) {
  const headers = { Authorization: `Bearer ${accountToken}` };
  const options = { method, headers };
  if (bodyObj !== null) {
    headers['Content-Type'] = 'application/json';
    options.body = JSON.stringify(bodyObj);
  }
  const response = await fetch(`${apiBase()}${path}`, options);
  const result = response.status === 204 ? {} : await response.json();
  if (response.status === 401) {
    accountToken = '';
    accountEmail = '';
    save('rd.token', '');
    ui.accountForm.hidden = false;
    ui.devicesView.hidden = true;
    setStatus('Phiên đăng nhập hết hạn. Đăng nhập lại.', true);
  }
  if (!response.ok) throw new Error(result.error || `Yêu cầu thất bại (${response.status})`);
  return result;
}

async function refreshDevices() {
  try {
    const result = await accountFetch('/api/devices');
    ui.deviceList.replaceChildren();
    for (const device of result.devices || []) {
      const row = document.createElement('div');
      row.className = 'device-row';

      const info = document.createElement('div');
      info.className = 'device-info';
      const nameEl = document.createElement('div');
      nameEl.className = 'device-name';
      nameEl.textContent = device.name || device.id;
      const meta = document.createElement('div');
      meta.className = 'device-meta';
      const dot = document.createElement('span');
      dot.className = `dot${device.online ? ' online' : ''}`;
      const state = document.createElement('span');
      state.textContent = `${device.online ? 'Trực tuyến' : 'Ngoại tuyến'} · ID ${device.id}`;
      meta.append(dot, state);
      info.append(nameEl, meta);

      const actions = document.createElement('div');
      actions.className = 'device-actions';

      const renameBtn = document.createElement('button');
      renameBtn.type = 'button';
      renameBtn.className = 'btn-ghost';
      renameBtn.title = 'Đổi tên';
      renameBtn.textContent = '✎';
      renameBtn.addEventListener('click', async () => {
        const nextName = prompt('Nhập tên mới cho máy tính:', device.name || device.id);
        if (!nextName || !nextName.trim()) return;
        try {
          await accountFetch(`/api/devices/${device.id}`, 'PATCH', { name: nextName.trim() });
          await refreshDevices();
        } catch (err) {
          setDevicesStatus(err.message || 'Không đổi được tên thiết bị.', true);
        }
      });

      const deleteBtn = document.createElement('button');
      deleteBtn.type = 'button';
      deleteBtn.className = 'btn-ghost';
      deleteBtn.title = 'Gỡ thiết bị';
      deleteBtn.textContent = '🗑';
      deleteBtn.addEventListener('click', async () => {
        if (!confirm(`Gỡ máy "${device.name || device.id}" khỏi tài khoản?`)) return;
        try {
          await accountFetch(`/api/devices/${device.id}`, 'DELETE');
          await refreshDevices();
        } catch (err) {
          setDevicesStatus(err.message || 'Không gỡ được thiết bị.', true);
        }
      });

      const connectBtn = document.createElement('button');
      connectBtn.type = 'button';
      connectBtn.className = 'btn-connect';
      connectBtn.textContent = 'Kết nối';
      connectBtn.disabled = !device.online;
      connectBtn.addEventListener('click', () => connectDevice(device.id));

      actions.append(renameBtn, deleteBtn, connectBtn);
      row.append(info, actions);
      ui.deviceList.append(row);
    }
    setDevicesStatus(result.devices?.length ? '' : 'Chưa có thiết bị. Mở "Liên kết tài khoản RemoteDesk" trên Windows hoặc ghép bằng mã.');
  } catch (error) {
    setDevicesStatus(error.message || 'Không tải được danh sách máy.', true);
  }
}

async function changePassword() {
  const currentPassword = ui.pwCurrent.value;
  const newPassword = ui.pwNew.value;
  if (!currentPassword || newPassword.length < 12) {
    setDevicesStatus('Mật khẩu mới phải có ít nhất 12 ký tự.', true);
    return;
  }
  try {
    await accountFetch('/api/auth/change-password', 'POST', { currentPassword, newPassword });
    ui.pwCurrent.value = '';
    ui.pwNew.value = '';
    ui.changePwForm.hidden = true;
    setDevicesStatus('Đã đổi mật khẩu thành công.');
  } catch (error) {
    const msg = error.message === 'invalid-credentials' ? 'Mật khẩu hiện tại không đúng.' : (error.message || 'Không đổi được mật khẩu.');
    setDevicesStatus(msg, true);
  }
}

async function createPairCode() {
  ui.pairBtn.disabled = true;
  setDevicesStatus('Đang tạo mã ghép máy…');
  try {
    const result = await accountFetch('/api/devices/pair-code', 'POST');
    ui.pairCommand.textContent = `remotedesk-host.exe --server "${ui.server.value.trim()}" --pair-code ${result.code}`;
    ui.pairCode.hidden = false;
    setDevicesStatus('Nhập mã này vào Host Windows để ghép máy.');
  } catch (error) {
    setDevicesStatus(error.message || 'Không tạo được mã ghép máy.', true);
  } finally {
    ui.pairBtn.disabled = false;
  }
}

async function logoutAccount() {
  let logoutError = '';
  try {
    if (accountToken) await accountFetch('/api/auth/logout', 'POST');
  } catch (error) {
    logoutError = error.message || 'Không thể thu hồi phiên trên máy chủ.';
  }
  accountToken = '';
  accountEmail = '';
  save('rd.token', '');
  save('rd.email', '');
  ui.accountForm.hidden = false;
  ui.devicesView.hidden = true;
  ui.pairCode.hidden = true;
  ui.pairCommand.textContent = '';
  ui.accountPassword.value = '';
  ui.deviceList.replaceChildren();
  setStatus(logoutError ? `Đã đăng xuất trên thiết bị này nhưng chưa thu hồi được phiên máy chủ: ${logoutError}` : 'Đã đăng xuất.', !!logoutError);
}

const REASONS = {
  offline: 'Máy tính không online hoặc sai ID',
  'bad-password': 'Sai mật khẩu',
  busy: 'Máy tính đang có phiên điều khiển khác',
  'rate-limited': 'Thử quá nhiều lần, vui lòng đợi 1 phút',
  unauthorized: 'Tài khoản không có quyền truy cập máy này.',
  'not-paired': 'Máy này chưa được ghép với tài khoản.',
};

// ---------- signaling ----------

function wsSend(m) {
  if (ws && ws.readyState === WebSocket.OPEN) ws.send(JSON.stringify(m));
}

function connectDevice(id) {
  const server = ui.server.value.trim();
  if (!accountToken || !id) return;
  save('rd.server', server);

  cleanup();
  pendingDeviceId = id;
  ui.devicesStatus.textContent = 'Đang xác thực tài khoản…';
  try {
    ws = new WebSocket(server);
  } catch {
    fail('Địa chỉ máy chủ không hợp lệ');
    return;
  }
  ws.onopen = () => {
    wsSend({ type: 'authenticate', token: accountToken });
  };
  ws.onmessage = (ev) => {
    let m;
    try { m = JSON.parse(ev.data); } catch { return; }
    onSignal(m).catch((err) => console.error(err));
  };
  ws.onerror = () => { if (!sessionShown) fail('Không kết nối được máy chủ'); };
  ws.onclose = () => {
    ws = null;
    if (!sessionShown) fail('Kết nối signaling đã đóng trước khi phiên bắt đầu');
  };
}

async function onSignal(m) {
  switch (m.type) {
    case 'authenticated':
      setDevicesStatus('Đang yêu cầu máy tính xác nhận…');
      wsSend({ type: 'connect', id: pendingDeviceId });
      break;
    case 'auth-error':
      fail(m.reason === 'unauthorized' ? 'Phiên đăng nhập hết hạn. Đăng nhập lại.' : `Lỗi xác thực: ${m.reason}`);
      if (m.reason === 'unauthorized') logoutAccount();
      break;
    case 'accepted':
      setStatus('Đang thiết lập kết nối trực tiếp…');
      createPeer(m.iceServers || []);
      break;
    case 'rejected':
      fail(REASONS[m.reason] || `Bị từ chối (${m.reason})`);
      break;
    case 'signal':
      if (pc) await onRemote(m.data || {});
      break;
    case 'peer-left':
      endSession('Máy tính đã ngắt kết nối');
      break;
    case 'error':
      fail(`Lỗi máy chủ: ${m.reason}`);
      break;
  }
}

// ---------- WebRTC ----------

function createPeer(iceServers) {
  pc = new RTCPeerConnection({ iceServers, bundlePolicy: 'max-bundle' });
  pc.onicecandidate = (e) => {
    if (e.candidate && e.candidate.candidate) {
      wsSend({ type: 'signal', data: { candidate: e.candidate.candidate, mid: e.candidate.sdpMid } });
    }
  };
  pc.ontrack = (e) => {
    tuneReceiver(e.receiver);
    ui.video.srcObject = e.streams[0] || new MediaStream([e.track]);
    ui.video.play().catch(() => { /* autoplay muted nên thường không lỗi */ });
  };
  pc.ondatachannel = (e) => setupChannel(e.channel);
  pc.onconnectionstatechange = () => {
    if (!pc) return;
    const s = pc.connectionState;
    if (s === 'connected') showSession();
    else if (s === 'failed') endSession('Kết nối thất bại (mạng chặn kết nối trực tiếp, cần TURN)');
    else if (s === 'closed') endSession('Đã ngắt kết nối');
  };
}

// Giảm độ trễ hiển thị tối đa phía nhận (Host cũng gửi playout-delay = 0).
function tuneReceiver(receiver) {
  try { receiver.jitterBufferTarget = 0; } catch { /* trình duyệt cũ */ }
  try { receiver.playoutDelayHint = 0; } catch { /* trình duyệt cũ */ }
}

async function onRemote(d) {
  if (d.sdp) {
    await pc.setRemoteDescription({ type: d.sdpType, sdp: d.sdp });
    for (const c of pendingCandidates) await pc.addIceCandidate(c).catch(() => {});
    pendingCandidates = [];
    if (d.sdpType === 'offer') {
      await pc.setLocalDescription(await pc.createAnswer());
      wsSend({ type: 'signal', data: { sdp: pc.localDescription.sdp, sdpType: 'answer' } });
    }
  } else if (d.candidate) {
    const c = { candidate: d.candidate, sdpMid: d.mid ?? '0' };
    if (!pc.remoteDescription) pendingCandidates.push(c);
    else await pc.addIceCandidate(c).catch(() => {});
  }
}

function setupChannel(ch) {
  ch.binaryType = 'arraybuffer';
  channels[ch.label] = ch;
  ch.onopen = () => {
    if (channels.motion && channels.events) input.attach(channels);
    if (ch.label === 'control') {
      sendControl({ t: 'quality', level: Number(qualitySlider.value) });
      startPing();
    }
  };
  ch.onmessage = (e) => ch.label === 'files' ? onTransferMessage(e.data) : onChannelMessage(e.data);
}

function onChannelMessage(data) {
  if (typeof data === 'string') {
    let m;
    try { m = JSON.parse(data); } catch { return; }
    if (m.t === 'display') input.setDisplay(m.w, m.h);
    else if (m.t === 'pong') dcRtt = performance.now() - m.ts;
    return;
  }
  const m = P.parse(data);
  if (!m) return;
  if (m.type === P.T.CursorPos) input.onCursorPos(m);
  else if (m.type === P.T.CursorShape) input.setCursorShape(m);
}

function sendControl(obj) {
  const ch = channels.control;
  if (ch && ch.readyState === 'open') ch.send(JSON.stringify(obj));
}

function sendTransfer(obj) {
  const ch = channels.files;
  if (!ch || ch.readyState !== 'open') {
    setTransferStatus('Kênh truyền dữ liệu chưa sẵn sàng', true);
    return false;
  }
  try {
    ch.send(JSON.stringify(obj));
    return true;
  } catch {
    setTransferStatus('Không gửi được lệnh truyền dữ liệu', true);
    return false;
  }
}

function setTransferStatus(text, isError = false) {
  ui.transferStatus.hidden = false;
  ui.transferMessage.textContent = text;
  ui.transferMessage.classList.toggle('error', isError);
}

function resetTransfer() {
  transfer = null;
}

function makeFileFrame(id, sequence, chunk) {
  const idBytes = new TextEncoder().encode(id);
  const frame = new Uint8Array(FILE_HEADER_BYTES + chunk.byteLength);
  frame.set(idBytes, 0);
  new DataView(frame.buffer).setUint32(32, sequence, true);
  frame.set(new Uint8Array(chunk), FILE_HEADER_BYTES);
  return frame.buffer;
}

async function waitForFileBuffer(ch) {
  while (ch.readyState === 'open' && ch.bufferedAmount > BUFFERED_SEND_LIMIT) {
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
  if (ch.readyState !== 'open') throw new Error('Kết nối truyền file đã đóng');
}

async function sendSelectedFile(file) {
  const ch = channels.files;
  if (!file || !ch || ch.readyState !== 'open') return;
  if (transfer) {
    setTransferStatus('Đang có một tác vụ truyền dữ liệu khác', true);
    return;
  }
  if (file.size > MAX_TRANSFER_BYTES) {
    setTransferStatus('File vượt giới hạn 64 MiB', true);
    return;
  }
  const bytes = new Uint8Array(16);
  crypto.getRandomValues(bytes);
  const id = Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join('');
  transfer = { direction: 'upload', id, file };
  if (sendTransfer({ t: 'upload-offer', id, name: file.name, size: file.size })) {
    setTransferStatus(`Đang chờ máy nhận xác nhận: ${file.name}`);
  } else {
    resetTransfer();
  }
}

async function sendSelectedFileChunks() {
  const current = transfer;
  const ch = channels.files;
  if (!current || current.direction !== 'upload' || !ch || ch.readyState !== 'open') return;
  try {
    let offset = 0, sequence = 0;
    while (offset < current.file.size) {
      await waitForFileBuffer(ch);
      const end = Math.min(offset + FILE_CHUNK_BYTES, current.file.size);
      const chunk = await current.file.slice(offset, end).arrayBuffer();
      ch.send(makeFileFrame(current.id, sequence++, chunk));
      offset = end;
      setTransferStatus(`Đang gửi ${current.file.name}: ${Math.floor(offset * 100 / current.file.size)}%`);
    }
    if (!sendTransfer({ t: 'file-complete', id: current.id })) {
      throw new Error('Không báo được máy nhận rằng file đã gửi xong');
    }
    setTransferStatus(`Đã gửi ${current.file.name}; đang chờ xác nhận lưu`);
  } catch (error) {
    sendTransfer({ t: 'file-cancel', id: current.id });
    resetTransfer();
    setTransferStatus(error.message || 'Gửi file thất bại', true);
  }
}

function requestHostFile() {
  if (transfer) {
    setTransferStatus('Đang có một tác vụ truyền dữ liệu khác', true);
    return;
  }
  transfer = { direction: 'requesting' };
  if (sendTransfer({ t: 'request-file' })) setTransferStatus('Chọn file trên máy nhận…');
  else resetTransfer();
}

function receiveFileChunk(data) {
  if (!transfer || transfer.direction !== 'download' || !(data instanceof ArrayBuffer) ||
      data.byteLength <= FILE_HEADER_BYTES) return;
  const id = new TextDecoder().decode(new Uint8Array(data, 0, 32));
  const sequence = new DataView(data).getUint32(32, true);
  const payload = data.byteLength - FILE_HEADER_BYTES;
  if (id !== transfer.id || sequence !== transfer.sequence || payload > FILE_CHUNK_BYTES ||
      transfer.received + payload > transfer.size) {
    sendTransfer({ t: 'file-cancel', id: transfer.id });
    resetTransfer();
    setTransferStatus('Dữ liệu file không hợp lệ; đã hủy', true);
    return;
  }
  transfer.chunks.push(data.slice(FILE_HEADER_BYTES));
  transfer.received += payload;
  transfer.sequence++;
  setTransferStatus(`Đang nhận ${transfer.name}: ${Math.floor(transfer.received * 100 / Math.max(transfer.size, 1))}%`);
}

function finishDownloadedFile() {
  if (!transfer || transfer.direction !== 'download') return;
  const current = transfer;
  if (current.received !== current.size) {
    sendTransfer({ t: 'file-cancel', id: current.id });
    resetTransfer();
    setTransferStatus('File nhận chưa đủ dữ liệu', true);
    return;
  }
  const blob = new Blob(current.chunks, { type: 'application/octet-stream' });
  if (downloadUrl) URL.revokeObjectURL(downloadUrl);
  downloadUrl = URL.createObjectURL(blob);
  ui.transferDownload.href = downloadUrl;
  ui.transferDownload.download = current.name;
  ui.transferDownload.hidden = false;
  current.readyToSave = true;
  setTransferStatus(`Đã nhận ${current.name}; bấm liên kết để lưu`);
}

async function onTransferMessage(data) {
  if (typeof data !== 'string') {
    receiveFileChunk(data);
    return;
  }
  let m;
  try { m = JSON.parse(data); } catch { return; }
  if (m.t === 'file-offer') {
    if (!transfer || transfer.direction !== 'requesting') {
      sendTransfer({ t: 'file-reject', id: m.id, reason: 'not-requested' });
      return;
    }
    if (typeof m.id !== 'string' || !/^[0-9a-f]{32}$/.test(m.id) ||
        typeof m.name !== 'string' || m.name.length > 255 ||
        !Number.isSafeInteger(m.size) || m.size < 0 || m.size > MAX_TRANSFER_BYTES) {
      sendTransfer({ t: 'file-reject', id: m.id, reason: 'invalid-or-too-large' });
      resetTransfer();
      setTransferStatus('File không hợp lệ hoặc vượt giới hạn 64 MiB', true);
      return;
    }
    if (!window.confirm(`Máy nhận muốn gửi file "${m.name}" (${(m.size / 1048576).toFixed(1)} MiB). Nhận file?`)) {
      sendTransfer({ t: 'file-reject', id: m.id, reason: 'declined' });
      resetTransfer();
      setTransferStatus('Đã từ chối nhận file');
      return;
    }
    transfer = { direction: 'download', id: m.id, name: m.name, size: m.size, received: 0, sequence: 0, chunks: [] };
    ui.transferDownload.hidden = true;
    sendTransfer({ t: 'file-accept', id: m.id });
    setTransferStatus(`Đang nhận ${m.name}: 0%`);
  } else if (m.t === 'file-accept' && transfer && transfer.direction === 'upload' && transfer.id === m.id) {
    setTransferStatus(`Đang gửi ${transfer.file.name}: 0%`);
    await sendSelectedFileChunks();
  } else if (m.t === 'file-complete' && transfer && transfer.direction === 'download' && transfer.id === m.id) {
    finishDownloadedFile();
  } else if (m.t === 'file-done' && transfer && transfer.direction === 'upload' && transfer.id === m.id) {
    setTransferStatus(`Đã lưu ${transfer.file.name} trên máy nhận`);
    resetTransfer();
  } else if (m.t === 'file-reject' || m.t === 'file-error' || m.t === 'file-cancel') {
    const reason = m.reason === 'cancelled' ? 'Đã hủy chọn file trên máy nhận' :
      m.reason === 'too-large' ? 'File vượt giới hạn 64 MiB' :
        m.reason === 'busy' ? 'Máy nhận đang bận truyền file' : 'Máy nhận từ chối hoặc không thể xử lý file';
    resetTransfer();
    setTransferStatus(reason, m.t !== 'file-cancel');
  } else if (m.t === 'clipboard-text' && typeof m.text === 'string') {
    if (new TextEncoder().encode(m.text).byteLength > MAX_CLIPBOARD_BYTES) {
      setTransferStatus('Clipboard vượt giới hạn 64 KiB', true);
      return;
    }
    try {
      await navigator.clipboard.writeText(m.text);
      setTransferStatus('Đã chép clipboard từ máy nhận vào máy này');
    } catch {
      window.prompt('Sao chép văn bản từ máy nhận:', m.text);
      setTransferStatus('Clipboard máy nhận đã nhận; nếu chưa tự chép, hãy sao chép trong hộp thoại');
    }
  } else if (m.t === 'clipboard-denied') {
    setTransferStatus('Người ở máy nhận không cho phép đọc clipboard', true);
  } else if (m.t === 'clipboard-error') {
    setTransferStatus('Không đọc được clipboard máy nhận hoặc nội dung quá dài', true);
  } else if (m.t === 'clipboard-result') {
    setTransferStatus(m.ok ? 'Đã cập nhật clipboard máy nhận' : 'Clipboard không được cập nhật', !m.ok);
  }
}

async function sendClipboardText() {
  let text;
  try {
    if (navigator.clipboard && navigator.clipboard.readText) text = await navigator.clipboard.readText();
  } catch { /* use the manual paste fallback */ }
  if (text === undefined) text = window.prompt('Dán hoặc nhập văn bản gửi tới máy nhận:');
  if (text === null || text === undefined) return;
  if (new TextEncoder().encode(text).byteLength > MAX_CLIPBOARD_BYTES) {
    setTransferStatus('Văn bản vượt giới hạn 64 KiB', true);
    return;
  }
  if (sendTransfer({ t: 'clipboard-set', text })) {
    setTransferStatus('Đang chờ máy nhận xác nhận cập nhật clipboard');
  }
}

function startPing() {
  clearInterval(pingTimer);
  pingTimer = setInterval(() => sendControl({ t: 'ping', ts: performance.now() }), 1000);
}

// ---------- phiên ----------

function showSession() {
  if (sessionShown) return;
  sessionShown = true;
  ui.connectView.hidden = true;
  ui.sessionView.hidden = false;
  document.body.classList.add('in-session');
  input.setMode(isTouch ? 'touchpad' : 'direct');
  updateModeButton();
  clearInterval(statsTimer);
  statsTimer = setInterval(updateStats, 1000);
  if (ws) ws.onclose = () => { ws = null; }; // P2P vẫn chạy khi signaling rớt
}

function endSession(reason) {
  const wasShown = sessionShown;
  cleanup();
  ui.sessionView.hidden = true;
  ui.connectView.hidden = false;
  ui.accountForm.hidden = !!accountToken;
  ui.devicesView.hidden = !accountToken;
  document.body.classList.remove('in-session');
  if (document.fullscreenElement) document.exitFullscreen().catch(() => {});
  if (accountToken) setDevicesStatus(reason, !wasShown);
  else setStatus(reason, !wasShown);
}

function fail(reason) {
  cleanup();
  ui.sessionView.hidden = true;
  ui.connectView.hidden = false;
  ui.accountForm.hidden = !!accountToken;
  ui.devicesView.hidden = !accountToken;
  document.body.classList.remove('in-session');
  if (accountToken) setDevicesStatus(reason, true);
  else setStatus(reason, true);
}

function cleanup() {
  if (transfer && transfer.id && channels.files && channels.files.readyState === 'open') {
    channels.files.send(JSON.stringify({ t: 'file-cancel', id: transfer.id }));
  }
  resetTransfer();
  input.detach();
  input.resetZoom();
  $('#quality').hidden = true;
  clearInterval(statsTimer);
  clearInterval(pingTimer);
  if (ws) {
    wsSend({ type: 'bye' });
    ws.onclose = ws.onerror = ws.onmessage = null;
    ws.close();
    ws = null;
  }
  if (pc) {
    pc.onconnectionstatechange = null;
    pc.close();
    pc = null;
  }
  channels = {};
  pendingCandidates = [];
  prevStats = null;
  dcRtt = null;
  frozenTicks = 0;
  sessionShown = false;
  pendingDeviceId = '';
  ui.video.srcObject = null;
  ui.transferStatus.hidden = true;
  ui.transferDownload.hidden = true;
  ui.transferDownload.removeAttribute('href');
  if (downloadUrl) URL.revokeObjectURL(downloadUrl);
  downloadUrl = null;
}

// ---------- thống kê ----------

async function updateStats() {
  if (!pc) return;
  const report = await pc.getStats();
  let v = null, pair = null;
  report.forEach((s) => {
    if (s.type === 'inbound-rtp' && s.kind === 'video') v = s;
    if (s.type === 'candidate-pair' && s.nominated && s.state === 'succeeded') pair = s;
  });
  if (!v) return;

  const cur = {
    t: v.timestamp,
    bytes: v.bytesReceived,
    jb: v.jitterBufferDelay || 0,
    jbn: v.jitterBufferEmittedCount || 0,
    dec: v.totalDecodeTime || 0,
    decn: v.framesDecoded || 0,
  };
  const p = prevStats;
  prevStats = cur;
  if (!p) return;

  const dt = (cur.t - p.t) / 1000;
  const kbps = ((cur.bytes - p.bytes) * 8) / dt / 1000;
  const fps = (cur.decn - p.decn) / dt;
  const jbMs = cur.jbn > p.jbn ? ((cur.jb - p.jb) / (cur.jbn - p.jbn)) * 1000 : 0;
  const decMs = cur.decn > p.decn ? ((cur.dec - p.dec) / (cur.decn - p.decn)) * 1000 : 0;

  let path = '?';
  if (pair) {
    const local = report.get(pair.localCandidateId);
    path = local && local.candidateType === 'relay' ? 'TURN relay' : 'P2P';
  }
  const rtt = pair && pair.currentRoundTripTime != null ? pair.currentRoundTripTime * 1000 : dcRtt;

  // Hình đứng mà vẫn nhận dữ liệu: xin keyframe để phục hồi.
  frozenTicks = fps < 0.5 && kbps > 50 ? frozenTicks + 1 : 0;
  if (frozenTicks >= 2) {
    sendControl({ t: 'keyframe' });
    frozenTicks = 0;
  }

  ui.stats.textContent = [
    `${v.frameWidth || '?'}x${v.frameHeight || '?'}  ${fps.toFixed(0)} fps  ${(kbps / 1000).toFixed(1)} Mbps`,
    `RTT ${rtt != null ? rtt.toFixed(0) : '?'} ms  ·  ${path}`,
    `jitter buffer ${jbMs.toFixed(1)} ms  ·  decode ${decMs.toFixed(1)} ms`,
    `mất gói ${v.packetsLost ?? 0}  ·  drop ${v.framesDropped ?? 0}`,
    `decoder ${v.decoderImplementation || '?'}${v.powerEfficientDecoder ? ' (HW)' : ''}`,
  ].join('\n');
}

// ---------- thanh công cụ ----------

function updateModeButton() {
  const btn = $('#btn-mode');
  btn.textContent = input.mode === 'touchpad' ? '🖱 Touchpad' : '👆 Chạm';
}

$('#btn-mode').addEventListener('click', () => {
  input.setMode(input.mode === 'touchpad' ? 'direct' : 'touchpad');
  updateModeButton();
});

// Mức chất lượng 1 (mượt, ít băng thông) .. 5 (nét). Bảng thông số thật nằm ở Host.
const QUALITY_NAMES = ['Tiết kiệm nhất · 960p, 15 fps', 'Mượt · 1280p, 24 fps', 'Cân bằng · 1600p, 30 fps',
  'Nét · 1920p, 30 fps', 'Cao nhất · 1920p, 60 fps'];
const qualitySlider = $('#quality-slider');

function showQuality() {
  $('#quality-label').textContent = QUALITY_NAMES[qualitySlider.value - 1];
}

qualitySlider.value = ['1', '2', '3', '4', '5'].includes(load('rd.quality')) ? load('rd.quality') : '3';
showQuality();
qualitySlider.addEventListener('input', showQuality);
qualitySlider.addEventListener('change', () => {
  save('rd.quality', qualitySlider.value);
  sendControl({ t: 'quality', level: Number(qualitySlider.value) });
  qualitySlider.blur(); // trả phím mũi tên lại cho máy đang điều khiển
});
$('#btn-quality').addEventListener('click', () => { $('#quality').hidden = !$('#quality').hidden; });

$('#btn-stats').addEventListener('click', () => { ui.stats.hidden = !ui.stats.hidden; });
$('#btn-zoom').addEventListener('click', () => input.resetZoom());
$('#btn-disconnect').addEventListener('click', () => endSession('Đã ngắt kết nối'));
$('#btn-file-send').addEventListener('click', () => ui.fileUpload.click());
$('#btn-file-get').addEventListener('click', requestHostFile);
$('#btn-clipboard-send').addEventListener('click', sendClipboardText);
ui.transferDownload.addEventListener('click', () => {
  const current = transfer;
  if (!current || current.direction !== 'download' || !current.readyToSave) return;
  if (sendTransfer({ t: 'file-done', id: current.id })) {
    resetTransfer();
    setTransferStatus(`Đã tải xuống ${current.name}`);
  }
});
$('#btn-clipboard-get').addEventListener('click', () => {
  if (sendTransfer({ t: 'clipboard-request' })) {
    setTransferStatus('Đang chờ máy nhận cho phép đọc clipboard');
  }
});
ui.fileUpload.addEventListener('change', () => {
  const file = ui.fileUpload.files && ui.fileUpload.files[0];
  if (file) sendSelectedFile(file);
  ui.fileUpload.value = '';
});

$('#btn-fullscreen').addEventListener('click', async () => {
  try {
    if (document.fullscreenElement) {
      await document.exitFullscreen();
    } else {
      await document.documentElement.requestFullscreen({ navigationUI: 'hide' });
      // Giữ các phím hệ thống (Alt+Tab, Win, Esc…) cho máy được điều khiển.
      if (navigator.keyboard && navigator.keyboard.lock) await navigator.keyboard.lock().catch(() => {});
    }
  } catch { /* iPhone Safari không hỗ trợ fullscreen cho trang */ }
});

$('#btn-keyboard').addEventListener('click', () => {
  const show = ui.keys.hidden;
  ui.keys.hidden = !show;
  if (show && isTouch) input.focusKeyboard();
  else input.blurKeyboard();
});

// Nút phím đặc biệt: không làm mất focus ô nhập (để bàn phím ảo không đóng).
ui.keys.addEventListener('pointerdown', (e) => { if (e.target.closest('button')) e.preventDefault(); });
ui.keys.addEventListener('click', (e) => {
  const b = e.target.closest('button');
  if (!b) return;
  if (b.dataset.action === 'cad') return input.sendCtrlAltDel();
  if (b.dataset.action === 'kbd') return input.focusKeyboard();
  const sc = SC[b.dataset.key];
  if (sc === undefined) return;
  if (b.dataset.sticky !== undefined) input.toggleSticky(sc);
  else input.pressWithSticky(sc);
});
input.onStickyChange = (set) => {
  ui.keys.querySelectorAll('[data-sticky]').forEach((b) => b.classList.toggle('on', set.has(SC[b.dataset.key])));
};

// Đẩy thanh phím lên trên bàn phím ảo của điện thoại.
if (window.visualViewport) {
  const vv = window.visualViewport;
  const place = () => {
    const offset = Math.max(0, window.innerHeight - vv.height - vv.offsetTop);
    ui.keys.style.bottom = `${offset}px`;
  };
  vv.addEventListener('resize', place);
  vv.addEventListener('scroll', place);
}

window.addEventListener('beforeunload', () => cleanup());
