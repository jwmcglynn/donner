#pragma once
/// @file
/// The process-wide scheduler that Donner entry points use when the caller passes none.

#include "donner/base/tasks/TaskScheduler.h"

namespace donner::tasks {

/**
 * The process-wide scheduler. The first call creates it with the options of the last successful
 * \ref ConfigureDefaultTaskScheduler call, or with default options, and later calls return the
 * same object. It lives until \ref ShutdownDefaultTaskScheduler or process exit. At exit it is
 * intentionally leaked rather than destroyed by a static destructor: its workers stay parked and
 * it stays reachable from a static pointer. A program that wants a clean exit calls
 * \ref ShutdownDefaultTaskScheduler.
 *
 * Safe to call from several threads at once; they all get the same scheduler. With threading
 * compiled out (see `donner/base/ThreadingConfig.h`) Donner takes no locks, and a program that
 * calls it from several threads must serialize those calls itself. Fails a release
 * assertion after \ref ShutdownDefaultTaskScheduler: the default scheduler is not re-created.
 * Options that the scheduler rejects fail its release assertions here, at first use.
 *
 * Tests of clients pass their own scheduler rather than use this one, so their worker counts are
 * explicit.
 */
TaskScheduler& DefaultTaskScheduler();

/**
 * Sets the options the default scheduler is created with, for example `{.workerCount = 0}` to run
 * every client serially on its calling thread. A later successful call replaces the options of an
 * earlier one.
 *
 * @param options The options for the default scheduler.
 * @return True if the options were stored. False, with nothing changed, once the default scheduler
 *   exists or after \ref ShutdownDefaultTaskScheduler. The options are not checked here:
 *   options the scheduler rejects fail at first use.
 */
bool ConfigureDefaultTaskScheduler(TaskSchedulerOptions options);

/**
 * Destroys the default scheduler, joining its workers. Fails a release assertion, as the
 * scheduler's destructor does, if a \ref TaskScope or \ref AdoptedThread of it is live. Afterwards
 * \ref DefaultTaskScheduler fails a release assertion and \ref ConfigureDefaultTaskScheduler
 * returns false, whether or not the scheduler had been created. A second call does nothing.
 *
 * No other thread may be using the default scheduler, or call \ref DefaultTaskScheduler, while
 * this runs.
 */
void ShutdownDefaultTaskScheduler();

namespace detail {

/// Test seam: called while the first \ref DefaultTaskScheduler call holds the creation lock,
/// after it found no scheduler and before it creates one. Null in production. The hook must not
/// call the default-scheduler functions, which take the same lock.
void SetDefaultTaskSchedulerCreationHook(void (*hook)());

}  // namespace detail
}  // namespace donner::tasks
