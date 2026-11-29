import game from 'libgame.so';
import { fileIo } from '@kit.CoreFileKit';
import { http } from '@kit.NetworkKit';
import { BusinessError } from '@kit.BasicServicesKit';

// Switch nn::hid::NpadButton bits (1:1 with platform/input.c)
const BTN_A: number = 1 << 0;
const BTN_B: number = 1 << 1;
const BTN_X: number = 1 << 2;
const BTN_Y: number = 1 << 3;
const BTN_STICK_L: number = 1 << 4;
const BTN_STICK_R: number = 1 << 5;
const BTN_L: number = 1 << 6;
const BTN_R: number = 1 << 7;
const BTN_ZL: number = 1 << 8;
const BTN_ZR: number = 1 << 9;
const BTN_PLUS: number = 1 << 10;
const BTN_MINUS: number = 1 << 11;
const BTN_LEFT: number = 1 << 12;
const BTN_UP: number = 1 << 13;
const BTN_RIGHT: number = 1 << 14;
const BTN_DOWN: number = 1 << 15;
const STICK_MAX: number = 32767;

// Virtual stick normalized centers/radii (radius normalized to width) — placed cleanly in thumb corners
const LS_CX: number = 0.115;
const LS_CY: number = 0.74;
const LS_R: number = 0.072;
const RS_CX: number = 0.74;
const RS_CY: number = 0.81;
const RS_R: number = 0.056;

enum PadRole { LS, RS, A, B, X, Y, L, R, ZL, ZR, Plus, Minus, Up, Down, Left, Right }
interface PadZone {
  role: PadRole;
  cx: number;
  cy: number;
  r: number;
  bit: number;
  label: string;
}

@Entry
@Component
struct Index {
  @StorageLink('filesDir') filesDir: string = '';
  @StorageLink('smoReady') smoReady: boolean = false;
  @StorageLink('smoErr') smoErr: string = '';
  @State status: string = '就绪';
  @State started: boolean = false;
  @State surfaceReady: boolean = false;
  @State romfsReady: boolean = false;
  @State pulling: string = '';
  @State showVirtualPad: boolean = true;
  @State xboxSwap: boolean = false;   // false=Switch原生布局, true=Xbox/PS习惯(A/B与X/Y对调)
  @State fpsText: string = '-- FPS';
  private pcAddr: string = '192.168.0.110:8000';
  private timerId: number = -1;
  private statusTimerId: number = -1;

  // Virtual touch controller state
  private overlayW: number = 900;
  private overlayH: number = 420;
  private aspect: number = 420 / 900;
  private vButtons: number = 0;
  private vlx: number = 0;
  private vly: number = 0;
  private vrx: number = 0;
  private vry: number = 0;
  private fingerZones: Map<number, PadRole> = new Map();
  private fingerButtons: Map<number, number> = new Map();
  private lsOwner: number = -1;
  private rsOwner: number = -1;

  // Physical Bluetooth/USB gamepad + keyboard state
  private pKeyBits: number = 0;
  private pAxisBits: number = 0;
  private plx: number = 0;
  private ply: number = 0;
  private prx: number = 0;
  private pry: number = 0;
  private physPadSeen: boolean = false;

  private ctx: CanvasRenderingContext2D = new CanvasRenderingContext2D(new RenderingContextSettings(true));
  private readonly zones: PadZone[] = [
    // Right ABXY (Switch diamond: A right, B bottom, X top, Y left)
    { role: PadRole.A, cx: 0.935, cy: 0.62, r: 0.029, bit: BTN_A, label: 'A' },
    { role: PadRole.B, cx: 0.885, cy: 0.73, r: 0.029, bit: BTN_B, label: 'B' },
    { role: PadRole.X, cx: 0.885, cy: 0.51, r: 0.029, bit: BTN_X, label: 'X' },
    { role: PadRole.Y, cx: 0.835, cy: 0.62, r: 0.029, bit: BTN_Y, label: 'Y' },
    // Shoulders (tucked cleanly into top corners away from logos)
    { role: PadRole.ZL, cx: 0.048, cy: 0.16, r: 0.028, bit: BTN_ZL, label: 'ZL' },
    { role: PadRole.L, cx: 0.115, cy: 0.16, r: 0.028, bit: BTN_L, label: 'L' },
    { role: PadRole.R, cx: 0.885, cy: 0.16, r: 0.028, bit: BTN_R, label: 'R' },
    { role: PadRole.ZR, cx: 0.952, cy: 0.16, r: 0.028, bit: BTN_ZR, label: 'ZR' },
    // Minus / Plus
    { role: PadRole.Minus, cx: 0.42, cy: 0.91, r: 0.021, bit: BTN_MINUS, label: '-' },
    { role: PadRole.Plus, cx: 0.58, cy: 0.91, r: 0.021, bit: BTN_PLUS, label: '+' },
    // Left D-Pad (above left stick)
    { role: PadRole.Up, cx: 0.115, cy: 0.37, r: 0.021, bit: BTN_UP, label: '▲' },
    { role: PadRole.Down, cx: 0.115, cy: 0.49, r: 0.021, bit: BTN_DOWN, label: '▼' },
    { role: PadRole.Left, cx: 0.070, cy: 0.43, r: 0.021, bit: BTN_LEFT, label: '◀' },
    { role: PadRole.Right, cx: 0.160, cy: 0.43, r: 0.021, bit: BTN_RIGHT, label: '▶' },
  ];

  aboutToAppear() {
    this.checkRomfs();
    if (AppStorage.get<string>('autopath') !== '0' && !this.romfsReady) {
      setTimeout(() => { this.pullFromPc(); }, 800);
    }
    if (AppStorage.get<string>('boot') !== '0') {
      this.timerId = setInterval(() => {
        if (this.smoReady && this.romfsReady && !this.started) {
          clearInterval(this.timerId);
          this.timerId = -1;
          this.startGame();
        }
      }, 2000) as number;
    }
  }

  aboutToDisappear() {
    if (this.timerId >= 0) clearInterval(this.timerId);
    if (this.statusTimerId >= 0) clearInterval(this.statusTimerId);
  }

  private checkRomfs(): void {
    try {
      const dir = `${this.filesDir}/smo/romfs`;
      let n = 0;
      const all: string[] = ['runtime-index.bin',
        'romfs.bin.000', 'romfs.bin.001', 'romfs.bin.002', 'romfs.bin.003', 'romfs.bin.004', 'romfs.bin.005'];
      for (let i = 0; i < all.length; i++) {
        if (fileIo.accessSync(`${dir}/${all[i]}`)) { n++; }
      }
      this.romfsReady = n === all.length;
    } catch (e) {
      this.romfsReady = false;
    }
  }

  private async pullFromPc(): Promise<void> {
    if (this.pulling !== '' || this.pcAddr === '') { return; }
    const dst = `${this.filesDir}/smo/romfs`;
    const wanted: string[] = ['runtime-index.bin',
      'romfs.bin.000', 'romfs.bin.001', 'romfs.bin.002', 'romfs.bin.003', 'romfs.bin.004', 'romfs.bin.005'];
    try {
      if (!fileIo.accessSync(dst)) { fileIo.mkdirSync(dst, true); }
      for (let i = 0; i < wanted.length; i++) {
        const name = wanted[i];
        this.pulling = `拉取 ${name} …`;
        await this.downloadOne(`http://${this.pcAddr}/${name}`, `${dst}/${name}`, name);
      }
      this.checkRomfs();
      this.pulling = this.romfsReady ? '拉取完成 ✓' : '拉取不完整（缺 runtime-index.bin 或首卷）';
    } catch (e) {
      if (this.pcAddr !== '127.0.0.1:8000') {
        this.pcAddr = '127.0.0.1:8000';
        this.pulling = '直连失败，改走 hdc 隧道重试…';
        setTimeout(() => { this.pulling = ''; this.pullFromPc(); }, 500);
        return;
      }
      this.pulling = `拉取失败：${(e as BusinessError).message ?? JSON.stringify(e)}`;
    }
  }

  private downloadOne(url: string, target: string, name: string): Promise<void> {
    return new Promise<void>((resolve, reject) => {
      const part = `${target}.part`;
      const session = http.createHttp();
      let fd = -1;
      let received = 0;
      let total = 0;
      let respCode = 0;
      let settled = false;
      const fail = (msg: string): void => {
        if (settled) { return; }
        settled = true;
        if (fd >= 0) { try { fileIo.closeSync(fd); } catch (e) { } }
        try { fileIo.unlinkSync(part); } catch (e) { }
        session.destroy();
        reject(new Error(msg));
      };
      try { fileIo.unlinkSync(part); } catch (e) { }
      fd = fileIo.openSync(part,
        fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC).fd;
      session.on('headersReceive', (h: Object) => {
        const rec = h as Record<string, string>;
        const cl = rec['content-length'];
        if (cl) { total = parseInt(cl, 10); }
      });
      session.on('dataReceive', (chunk: ArrayBuffer) => {
        if (fd < 0) { return; }
        fileIo.writeSync(fd, chunk);
        received += chunk.byteLength;
        this.pulling = total > 0
          ? `${name}：${Math.floor(received / 1048576)} / ${Math.floor(total / 1048576)} MB`
          : `${name}：${Math.floor(received / 1048576)} MB`;
      });
      session.on('dataEnd', () => {
        if (settled) { return; }
        let waits = 0;
        const judge = (): void => {
          if (respCode === 0 && waits < 20) { waits++; setTimeout(judge, 100); return; }
          if (settled) { return; }
          settled = true;
          if (fd >= 0) { try { fileIo.closeSync(fd); } catch (e) { } }
          session.destroy();
          if (respCode !== 200) {
            try { fileIo.unlinkSync(part); } catch (e) { }
            reject(new Error(`HTTP ${respCode}`));
            return;
          }
          try { fileIo.unlinkSync(target); } catch (e) { }
          fileIo.moveFileSync(part, target);
          resolve();
        };
        judge();
      });
      const opts: http.HttpRequestOptions = {
        usingCache: false, connectTimeout: 15000, readTimeout: 300000
      };
      session.requestInStream(url, opts, (err: BusinessError, code: number) => {
        if (err) { fail(`连接失败：${err.message}`); return; }
        respCode = code;
      });
    });
  }

  private startGame(): void {
    if (this.started) { return; }
    game.setLang('zh-Hans');
    const dir = `${this.filesDir}/smo`;
    const rc: number = game.start(dir);
    this.status = rc === 0 ? '运行中' : `启动失败 rc=${rc}`;
    this.started = true;
    this.statusTimerId = setInterval(() => {
      const fps: number = game.liveFps();
      this.fpsText = fps > 0 ? `${fps.toFixed(1)} FPS` : '-- FPS';
      const s: number = game.status();
      if (s === 2) {
        this.status = '游戏线程已退出';
        this.started = false;
        clearInterval(this.statusTimerId);
        this.statusTimerId = -1;
      }
    }, 500) as number;
  }

  // ---- Virtual touch gamepad ----
  private hitZone(x: number, y: number): PadZone | null {
    for (let i = 0; i < this.zones.length; i++) {
      const z = this.zones[i];
      const dx = (x - z.cx) / z.r;
      const dy = (y - z.cy) * this.aspect / z.r;
      if (dx * dx + dy * dy <= 1.25) { return z; }
    }
    return null;
  }

  private inStick(x: number, y: number, cx: number, cy: number, r: number): boolean {
    const dx = (x - cx) / r;
    const dy = (y - cy) * this.aspect / r;
    return dx * dx + dy * dy <= 1.35;
  }

  private updateStickFromFinger(t: TouchObject, w: number, h: number): void {
    if (t.id === this.lsOwner) {
      const nx: number = (t.x - LS_CX * w) / (LS_R * w);
      const ny: number = (t.y - LS_CY * h) / (LS_R * w);
      const n: number = Math.sqrt(nx * nx + ny * ny);
      if (n < 0.06) {
        this.vlx = 0;
        this.vly = 0;
      } else {
        const mag: number = Math.min(n, 1.0);
        this.vlx = Math.round((nx / n) * mag * STICK_MAX);
        this.vly = Math.round((-ny / n) * mag * STICK_MAX);   // up positive for Switch HID
      }
    } else if (t.id === this.rsOwner) {
      const nx: number = (t.x - RS_CX * w) / (RS_R * w);
      const ny: number = (t.y - RS_CY * h) / (RS_R * w);
      const n: number = Math.sqrt(nx * nx + ny * ny);
      if (n < 0.06) {
        this.vrx = 0;
        this.vry = 0;
      } else {
        const mag: number = Math.min(n, 1.0);
        this.vrx = Math.round((nx / n) * mag * STICK_MAX);
        this.vry = Math.round((-ny / n) * mag * STICK_MAX);
      }
    }
  }

  private pushVPad(): void {
    game.setPad(this.vButtons, this.vlx, this.vly, this.vrx, this.vry);
    if (this.showVirtualPad) {
      this.drawPad();
    }
  }

  private handleTouch(event: TouchEvent): void {
    if (!this.showVirtualPad) { return; }
    const aw: number = event.target.area.width as number;
    const ah: number = event.target.area.height as number;
    const w: number = aw > 0 ? aw : this.overlayW;
    const h: number = ah > 0 ? ah : this.overlayH;
    const changed: TouchObject[] = event.changedTouches ?? [];
    const all: TouchObject[] = event.touches ?? [];
    if (event.type === TouchType.Down) {
      for (let i = 0; i < changed.length; i++) {
        const t = changed[i];
        const x: number = t.x / w;
        const y: number = t.y / h;
        const zone = this.hitZone(x, y);
        if (zone) {
          this.fingerZones.set(t.id, zone.role);
          this.fingerButtons.set(t.id, zone.bit);
          this.vButtons |= zone.bit;
        } else if (this.inStick(x, y, LS_CX, LS_CY, LS_R)) {
          this.lsOwner = t.id;
          this.fingerZones.set(t.id, PadRole.LS);
          this.updateStickFromFinger(t, w, h);
        } else if (this.inStick(x, y, RS_CX, RS_CY, RS_R)) {
          this.rsOwner = t.id;
          this.fingerZones.set(t.id, PadRole.RS);
          this.updateStickFromFinger(t, w, h);
        }
      }
    } else if (event.type === TouchType.Move) {
      for (let i = 0; i < all.length; i++) {
        const t = all[i];
        if (t.id === this.lsOwner || t.id === this.rsOwner) {
          this.updateStickFromFinger(t, w, h);
        }
      }
    } else if (event.type === TouchType.Up || event.type === TouchType.Cancel) {
      for (let i = 0; i < changed.length; i++) {
        const t = changed[i];
        const role: PadRole | undefined = this.fingerZones.get(t.id);
        this.fingerZones.delete(t.id);
        this.fingerButtons.delete(t.id);
        if (role === PadRole.LS) {
          if (t.id === this.lsOwner) { this.lsOwner = -1; this.vlx = 0; this.vly = 0; }
        } else if (role === PadRole.RS) {
          if (t.id === this.rsOwner) { this.rsOwner = -1; this.vrx = 0; this.vry = 0; }
        } else {
          this.vButtons = 0;
          this.fingerButtons.forEach((bit: number) => { this.vButtons |= bit; });
        }
      }
    }
    this.pushVPad();
  }

  private drawPad(): void {
    const w: number = this.overlayW;
    const h: number = this.overlayH;
    if (w <= 0 || h <= 0) { return; }
    const c: CanvasRenderingContext2D = this.ctx;
    c.clearRect(0, 0, w, h);
    if (!this.showVirtualPad) { return; }
    this.drawStick(c, w, h, LS_CX, LS_CY, LS_R, this.vlx, this.vly, 'L');
    this.drawStick(c, w, h, RS_CX, RS_CY, RS_R, this.vrx, this.vry, 'R');
    for (let i = 0; i < this.zones.length; i++) {
      const z = this.zones[i];
      const px: number = z.cx * w;
      const py: number = z.cy * h;
      const pr: number = z.r * w;
      const pressed: boolean = (this.vButtons & z.bit) !== 0;
      c.beginPath();
      c.arc(px, py, pr, 0, Math.PI * 2);
      c.fillStyle = pressed ? 'rgba(235, 64, 52, 0.55)' : 'rgba(255, 255, 255, 0.13)';
      c.fill();
      c.strokeStyle = pressed ? 'rgba(255, 255, 255, 0.85)' : 'rgba(255, 255, 255, 0.38)';
      c.lineWidth = pressed ? 2 : 1.2;
      c.stroke();
      c.fillStyle = pressed ? 'rgba(255, 255, 255, 0.98)' : 'rgba(255, 255, 255, 0.72)';
      c.font = `bold ${Math.round(pr * 0.78)}px sans-serif`;
      c.textAlign = 'center';
      c.textBaseline = 'middle';
      c.fillText(z.label, px, py);
    }
  }

  private drawStick(c: CanvasRenderingContext2D, w: number, h: number, cx: number, cy: number, r: number,
    vx: number, vy: number, tag: string): void {
    const px: number = cx * w;
    const py: number = cy * h;
    const pr: number = r * w;
    c.beginPath();
    c.arc(px, py, pr, 0, Math.PI * 2);
    c.fillStyle = 'rgba(255, 255, 255, 0.08)';
    c.fill();
    c.strokeStyle = 'rgba(255, 255, 255, 0.35)';
    c.lineWidth = 1.2;
    c.stroke();
    const kx: number = px + (vx / STICK_MAX) * pr * 0.58;
    const ky: number = py - (vy / STICK_MAX) * pr * 0.58;
    c.beginPath();
    c.arc(kx, ky, pr * 0.38, 0, Math.PI * 2);
    c.fillStyle = (vx !== 0 || vy !== 0) ? 'rgba(235, 64, 52, 0.55)' : 'rgba(255, 255, 255, 0.28)';
    c.fill();
    c.strokeStyle = 'rgba(255, 255, 255, 0.65)';
    c.lineWidth = 1.2;
    c.stroke();
    c.fillStyle = 'rgba(255, 255, 255, 0.65)';
    c.font = `bold ${Math.round(pr * 0.30)}px sans-serif`;
    c.textAlign = 'center';
    c.textBaseline = 'middle';
    c.fillText(tag, kx, ky);
  }

  // ---- Physical Bluetooth / USB Gamepad + Keyboard ----
  private pushPhysPad(): void {
    game.setPhysPad(this.pKeyBits | this.pAxisBits, this.plx, this.ply, this.prx, this.pry);
  }

  private mapKeyCode(code: number): number {
    // Official HarmonyOS KEYCODE_BUTTON_* (oh_key_code.h, API 22)
    if (code === 2301) { return this.xboxSwap ? BTN_B : BTN_A; }   // KEYCODE_BUTTON_A
    if (code === 2302) { return this.xboxSwap ? BTN_A : BTN_B; }   // KEYCODE_BUTTON_B
    if (code === 2304) { return this.xboxSwap ? BTN_Y : BTN_X; }   // KEYCODE_BUTTON_X
    if (code === 2305) { return this.xboxSwap ? BTN_X : BTN_Y; }   // KEYCODE_BUTTON_Y
    if (code === 2307) { return BTN_L; }                           // KEYCODE_BUTTON_L1
    if (code === 2308) { return BTN_R; }                           // KEYCODE_BUTTON_R1
    if (code === 2309) { return BTN_ZL; }                          // KEYCODE_BUTTON_L2
    if (code === 2310) { return BTN_ZR; }                          // KEYCODE_BUTTON_R2
    if (code === 2311) { return BTN_MINUS; }                       // KEYCODE_BUTTON_SELECT
    if (code === 2312) { return BTN_PLUS; }                        // KEYCODE_BUTTON_START
    if (code === 2314) { return BTN_STICK_L; }                     // KEYCODE_BUTTON_THUMBL
    if (code === 2315) { return BTN_STICK_R; }                     // KEYCODE_BUTTON_THUMBR
    // D-Pad + Keyboard fallback
    if (code === 2012 || code === 2039) { return BTN_UP; }         // DPAD_UP / W
    if (code === 2013 || code === 2035) { return BTN_DOWN; }       // DPAD_DOWN / S
    if (code === 2014 || code === 2017) { return BTN_LEFT; }       // DPAD_LEFT / A
    if (code === 2015 || code === 2020) { return BTN_RIGHT; }      // DPAD_RIGHT / D
    if (code === 2054 || code === 2052 || code === 2026) { return BTN_A; }   // Enter / Space / J
    if (code === 2053 || code === 2027) { return BTN_B; }          // Backspace / K
    if (code === 2025) { return BTN_X; }                           // I
    if (code === 2037) { return BTN_Y; }                           // U
    if (code === 2047) { return BTN_ZL; }                          // LShift
    if (code === 2048) { return BTN_ZR; }                          // RShift
    if (code === 2070 || code === 1) { return BTN_PLUS; }          // Esc
    return 0;
  }

  private handleKeyEvent(event: KeyEvent): void {
    const bit: number = this.mapKeyCode(event.keyCode);
    if (bit === 0) { return; }
    const down: boolean = event.type === KeyType.Down;
    this.pKeyBits = down ? (this.pKeyBits | bit) : (this.pKeyBits & ~bit);
    if (event.keyCode >= 2301 && event.keyCode <= 2315 && !this.physPadSeen) {
      this.physPadSeen = true;
      this.showVirtualPad = false;
      this.drawPad();
    }
    this.pushPhysPad();
    event.stopPropagation();
  }

  private normAxis(v: number | undefined, invert: boolean): number {
    if (v === undefined || Math.abs(v) < 0.10) { return 0; }
    const c: number = Math.max(-1.0, Math.min(1.0, invert ? -v : v));
    return Math.round(c * STICK_MAX);
  }

  private handleFocusAxis(event: FocusAxisEvent): void {
    const m: Map<AxisModel, number> = event.axisMap;
    if (!m) { return; }
    this.plx = this.normAxis(m.get(AxisModel.ABS_X), false);
    this.ply = this.normAxis(m.get(AxisModel.ABS_Y), true);
    this.prx = this.normAxis(m.get(AxisModel.ABS_Z), false);
    this.pry = this.normAxis(m.get(AxisModel.ABS_RZ), true);
    let abits: number = 0;
    const brake: number = m.get(AxisModel.ABS_BRAKE) ?? 0;
    const gas: number = m.get(AxisModel.ABS_GAS) ?? 0;
    const hx: number = m.get(AxisModel.ABS_HAT0X) ?? 0;
    const hy: number = m.get(AxisModel.ABS_HAT0Y) ?? 0;
    if (brake > 0.25) { abits |= BTN_ZL; }
    if (gas > 0.25) { abits |= BTN_ZR; }
    if (hx < -0.5) { abits |= BTN_LEFT; }
    if (hx > 0.5) { abits |= BTN_RIGHT; }
    if (hy < -0.5) { abits |= BTN_UP; }
    if (hy > 0.5) { abits |= BTN_DOWN; }
    this.pAxisBits = abits;
    if (!this.physPadSeen && (this.plx !== 0 || this.ply !== 0 || this.prx !== 0 || this.pry !== 0 || abits !== 0)) {
      this.physPadSeen = true;
      this.showVirtualPad = false;
      this.drawPad();
    }
    this.pushPhysPad();
    event.stopPropagation();
  }

  build() {
    Stack({ alignContent: Alignment.TopStart }) {
      XComponent({ id: 'game', type: XComponentType.SURFACE, libraryname: 'game' })
        .width('100%')
        .height('100%')
        .backgroundColor('#000000')
        .onLoad(() => {
          this.surfaceReady = game.surfaceProbe() === 1;
          this.status = this.surfaceReady ? 'surface 已就绪' : 'surface 未上报';
        })

      // Transparent virtual gamepad overlay (toggleable, auto-hides when physical controller is used)
      if (this.started) {
        Canvas(this.ctx)
          .width('100%')
          .height('100%')
          .hitTestBehavior(HitTestMode.Transparent)
          .onReady(() => this.drawPad())
      }

      // Compact floating HUD at top-center (FPS + toggle virtual pad + NS/XB layout)
      if (this.started) {
        Row({ space: 8 }) {
          Text(this.fpsText)
            .fontSize(11)
            .fontColor('#e0f7fa')
            .padding({ left: 8, right: 8, top: 3, bottom: 3 })
            .backgroundColor('rgba(0,0,0,0.42)')
            .borderRadius(10)
          Text(this.showVirtualPad ? '隐藏手柄' : '显示手柄')
            .fontSize(11)
            .fontColor('#ffffff')
            .padding({ left: 8, right: 8, top: 3, bottom: 3 })
            .backgroundColor('rgba(0,0,0,0.42)')
            .borderRadius(10)
            .hitTestBehavior(HitTestMode.Block)
            .onClick(() => {
              this.showVirtualPad = !this.showVirtualPad;
              if (!this.showVirtualPad) {
                this.vButtons = 0; this.vlx = 0; this.vly = 0; this.vrx = 0; this.vry = 0;
                this.lsOwner = -1; this.rsOwner = -1;
                this.fingerZones.clear(); this.fingerButtons.clear();
                game.setPad(0, 0, 0, 0, 0);
              }
              this.drawPad();
            })
          Text(this.xboxSwap ? 'XB布局' : 'NS布局')
            .fontSize(11)
            .fontColor('#ffe082')
            .padding({ left: 8, right: 8, top: 3, bottom: 3 })
            .backgroundColor('rgba(0,0,0,0.42)')
            .borderRadius(10)
            .hitTestBehavior(HitTestMode.Block)
            .onClick(() => {
              this.xboxSwap = !this.xboxSwap;
            })
        }
        .width('100%')
        .justifyContent(FlexAlign.Center)
        .padding({ top: 6 })
        .hitTestBehavior(HitTestMode.Transparent)
      }

      // Boot overlay (hides automatically once game starts)
      if (!this.started) {
        Column({ space: 6 }) {
          Text(this.status).fontSize(12).fontColor('#4fc3f7')
          if (this.smoErr !== '') {
            Text(this.smoErr).fontSize(11).fontColor('#ff5252')
          }
          if (this.pulling !== '') {
            Text(this.pulling).fontSize(11).fontColor('#b0bec5')
          }
          Text(`surface=${this.surfaceReady ? 'OK' : '...'} · RomFS=${this.romfsReady ? 'OK' : '未就绪'} · 就绪后自动启动`)
            .fontSize(11).opacity(0.55)
        }
        .align(Alignment.TopStart)
        .padding({ top: 18, left: 12, right: 12 })
      }
    }
    .width('100%').height('100%')
    .backgroundColor('#000000')
    .focusable(true)
    .focusOnTouch(true)
    .defaultFocus(true)
    .onAreaChange((_oldValue: Area, newValue: Area) => {
      const w: number = newValue.width as number;
      const h: number = newValue.height as number;
      if (w > 0 && h > 0) {
        this.overlayW = w;
        this.overlayH = h;
        this.aspect = h / w;
        if (this.started) {
          this.drawPad();
        }
      }
    })
    .onTouch((event: TouchEvent) => this.handleTouch(event))
    .onKeyEvent((event: KeyEvent) => this.handleKeyEvent(event))
    .onFocusAxisEvent((event: FocusAxisEvent) => this.handleFocusAxis(event))
  }
}
