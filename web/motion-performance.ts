/** Bounded diagnostics, containing timings and counters only (never book contents). */
export interface MotionRecord {
  effect: string;
  direction: number;
  spread: boolean;
  stages: Record<string, number>;
  poolHits: number;
  snapshots: number;
  keyframesCached: boolean;
  decodedImages: number;
  imageLayers: number;
  positionCacheHits: number;
  sceneHits: number;
  outcome: 'completed' | 'cancelled' | 'failed';
}

const records: MotionRecord[] = [];
export const motionPerformance = () => structuredClone(records);

if (typeof window !== 'undefined') {
  Object.assign(window, { drReaderMotionPerformance: motionPerformance });
}

export class MotionTiming {
  readonly started: number;
  readonly record: MotionRecord;

  constructor(effect: string, direction: number, spread: boolean, requestedAt = performance.now()) {
    this.started = requestedAt;
    this.record = { effect, direction, spread, stages: { input: 0 }, poolHits: 0,
      snapshots: 0, keyframesCached: false, decodedImages: 0, imageLayers: 0, positionCacheHits: 0,
      sceneHits: 0, outcome: 'completed' };
    this.stage('changeStarted');
  }

  stage(name: string): void {
    this.record.stages[name] ??= performance.now() - this.started;
  }

  finish(outcome: MotionRecord['outcome']): void {
    this.stage('complete');
    this.record.outcome = outcome;
    records.push(this.record);
    if (records.length > 60) records.shift();
    // Keep one entry available to DevTools; tracing retains the full event history.
    performance.clearMeasures('dr-reader:page-turn');
    performance.measure('dr-reader:page-turn', { start: this.started, detail: this.record });
  }
}
