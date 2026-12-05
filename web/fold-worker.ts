import { foldFrames, type FoldPlan } from './fold-turn.ts';

// The exact same geometry runs here and in the fallback; no DOM, fonts or book text crosses threads.
self.onmessage = (event: MessageEvent<{ id: number; plan: FoldPlan }>) => {
  self.postMessage({ id: event.data.id, frames: foldFrames(event.data.plan) });
};
