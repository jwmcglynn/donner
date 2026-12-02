export function resourceQueuesAreQuiescent(workers, framesInFlight, parkedSchedulerWorkers = 0) {
  if (
    workers.length === 0 || framesInFlight !== 0 || !Number.isInteger(parkedSchedulerWorkers)
    || parkedSchedulerWorkers < 0
  ) {
    return false;
  }
  let parkedCount = 0;
  for (const owner of workers) {
    if (owner.unavailable && !owner.gpu && owner.ageMs === undefined) {
      if (++parkedCount > parkedSchedulerWorkers) return false;
      continue;
    }
    if (
      owner.unavailable || !Number.isFinite(owner.ageMs) || owner.ageMs < 0 || owner.ageMs >= 5000
    ) {
      return false;
    }
    if (owner.gpu && owner.gpu.pendingSubmissions !== 0) {
      return false;
    }
  }
  return workers.some((owner) => !owner.unavailable && owner.gpu);
}
