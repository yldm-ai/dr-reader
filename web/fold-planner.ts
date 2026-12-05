import { foldFrames, type FoldFrames, type FoldPlan } from './fold-turn.ts';

const plans = new Map<string, Promise<FoldFrames>>();
let worker: Worker | undefined;
let unavailable = false;
let sequence = 0;
const requests = new Map<number, { resolve: (frames: FoldFrames) => void; reject: () => void }>();

function stopWorker(): void {
  unavailable = true;
  worker?.terminate();
  worker = undefined;
  for (const request of requests.values()) request.reject();
  requests.clear();
}

async function calculate(plan: FoldPlan): Promise<FoldFrames> {
  if (unavailable || typeof Worker === 'undefined') return foldFrames(plan);
  try {
    if (!worker) {
      worker = new Worker(new URL('./fold-worker.ts', import.meta.url), { type: 'module' });
      worker.onmessage = (event: MessageEvent<{ id: number; frames: FoldFrames }>) => {
        requests.get(event.data.id)?.resolve(event.data.frames);
        requests.delete(event.data.id);
      };
      worker.onerror = event => { event.preventDefault(); stopWorker(); };
      worker.onmessageerror = stopWorker;
    }
    return await new Promise<FoldFrames>((resolve, reject) => {
      const id = ++sequence;
      // Unsupported module workers/CSP must never block a turn indefinitely.
      const timer = setTimeout(stopWorker, 2000);
      requests.set(id, {
        resolve: frames => { clearTimeout(timer); resolve(frames); },
        reject: () => { clearTimeout(timer); reject(new Error('Fold worker unavailable')); },
      });
      worker!.postMessage({ id, plan });
    });
  } catch {
    stopWorker();
    return foldFrames(plan);
  }
}

/** A small geometry cache shared across chapters; values contain no DOM or book contents. */
export function planFold(plan: FoldPlan): { cached: boolean; frames: Promise<FoldFrames> } {
  const key = JSON.stringify([plan.width, plan.height, plan.spread, plan.forward, plan.corner, !!plan.edge, plan.duration]);
  const found = plans.get(key);
  if (found) { plans.delete(key); plans.set(key, found); return { cached: true, frames: found }; }
  const frames = calculate(plan);
  plans.set(key, frames);
  if (plans.size > 16) plans.delete(plans.keys().next().value!);
  return { cached: false, frames };
}
