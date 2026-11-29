export class game {
  static start(gameDir: string): number;
  static stop(): void;
  static status(): number;
  static surfaceProbe(): number;
  static setPad(buttons: number, lx: number, ly: number, rx: number, ry: number): void;
  static setPhysPad(buttons: number, lx: number, ly: number, rx: number, ry: number): void;
  static setLang(lang: string): void;
  static liveFps(): number;
}
