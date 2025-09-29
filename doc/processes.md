# Processes and Multitasking in Basekernel

This document explains how processes are represented, scheduled, and switched in Basekernel, with citations to relevant source files.

## Key Files

- `kernel/process.h`, `kernel/process.c`: Process model, queues, context switching, lifecycle
- `kernel/clock.c`: PIT timer, sleep/wakeup, preemption hook
- `kernel/interrupt.c`: Interrupt dispatch, CPU blocking/unblocking
- `kernel/syscall_handler.c`: Process-related syscalls (yield, sleep, run, exec, fork, wait, kill, reap)
- `kernel/main.c`: Kernel initialization sequence and subsystem bring-up

## Process Model

Defined in `kernel/process.h`:

- `struct process` fields of interest:
  - `pagetable`: per-process address space (CR3 switched on context switch)
  - `kstack`, `kstack_top`, `kstack_ptr`: per-process kernel stack and context storage
  - `ktable[PROCESS_MAX_OBJECTS]`: open kernel objects (files, consoles, windows, pipes)
  - `pid`, `ppid`: identity and parent linkage
  - `vm_data_size`, `vm_stack_size`: user memory layout
  - `state`: one of `PROCESS_STATE_{CRADLE, READY, RUNNING, BLOCKED, GRAVE}`

Global structures in `kernel/process.c`:

- `current`: pointer to currently running process
- `ready_list`: FIFO of runnable processes
- `grave_list`: exited processes pending cleanup
- `grave_watcher_list`: parents waiting for children (`wait`)

## Scheduling and Context Switch

- Core switch: `process_switch(newstate)` (`kernel/process.c`)
  - Saves general-purpose registers to the current process' kernel stack
  - Transitions `current` to `READY` (enqueue), `GRAVE` (enqueue), or is placed on a wait queue by `process_wait()`
  - Picks next runnable process from `ready_list`; if none, idles (`interrupt_wait()` → `sti; hlt`) until an IRQ arrives
  - Restores next process' address space (`mov cr3`) and kernel stack; pops registers and resumes

- Cooperative yield: `process_yield()` calls `process_switch(PROCESS_STATE_READY)`

- Blocking:
  - `process_wait(list*)` enqueues `current` onto a wait list and switches to `BLOCKED`
  - `process_wakeup()` / `process_wakeup_all()` move blocked processes back to `READY`

- Exit and cleanup:
  - `process_exit(code)` sets `exitcode`, transitions to `GRAVE`, and wakes parent in `grave_watcher_list`
  - `process_reap(pid)` or `process_reap_all()` frees exited processes

## Timer, Sleep, and (Optional) Preemption

- PIT timer setup in `clock_init()` (`kernel/clock.c`):
  - Frequency: `CLICKS_PER_SECOND = 20` (50 ms per tick)
  - IRQ 0 handler `clock_interrupt()` increments tick counters, wakes sleep queue, and once per second triggers preemption

- Sleep: `clock_wait(ms)` used by `sys_process_sleep(ms)`
  - Loops: `process_wait(&queue)` until elapsed time ≥ requested
  - `clock_interrupt()` calls `process_wakeup_all(&queue)` each tick

- Preemption: `process_preempt()`
  - Only runs a switch if `allow_preempt` is non-zero and there is someone in `ready_list`
  - `allow_preempt` defaults to 0 in `kernel/process.c` and is not set to 1 by default in-tree, so scheduling is cooperative unless you enable it

## Process Creation Paths

Implemented in `kernel/syscall_handler.c`:

- `sys_process_run(fd, argc, argv)`:
  - Creates child (`process_create()`), temporarily switches to child address space
  - Loads ELF from `fd` (`elf_load()`), resets stacks (`process_stack_reset()`, `process_kstack_reset()`), passes args (`process_pass_arguments()`)
  - Restores parent address space and enqueues the child via `process_launch()`

- `sys_process_wrun(...)`: Like `run` but with selective FD inheritance/remapping (e.g., window descriptors)

- `sys_process_exec(fd, argc, argv)`:
  - Replaces current process image, resets stacks, passes args, then `process_yield()` to jump into new image

- `sys_process_fork()`:
  - Duplicates address space (`pagetable_duplicate()`), copies kernel stack context (`process_kstack_copy()`), enqueues child

- `sys_process_wait(info, timeout)` / `sys_process_reap(pid)` / `sys_process_kill(pid)` manage child lifecycle and termination

## Default Multitasking Behavior

- As shipped, Basekernel uses cooperative multitasking:
  - Processes run until they yield, block (sleep/I-O), exit, or fault
  - If you enable preemption, a timer interrupt can periodically rotate the `READY` queue

- Ready queue policy:
  - FIFO round-robin (no priorities by default)

## Enabling and Tuning Preemption

- Enable preemption by setting `allow_preempt = 1;` after `process_init();` in `kernel/main.c`
- Adjust time slice in `kernel/clock.c`:
  - Call `process_preempt()` every tick (move it out of the once-per-second branch)
  - Or increase `CLICKS_PER_SECOND` to shorten tick duration (ensure PIT limits)

## Notable Implementation Details

- Address space switch is performed by writing CR3 (`movl %0, %%cr3`) in `process_switch()`
- User context is stored/restored via a per-process `struct x86_stack` placed on the process kernel stack
- When no processes are ready, the CPU idles with interrupts enabled (`sti; hlt`) to save cycles until an interrupt wakes something

## Quick Function Map

- `process_create()`, `process_delete()`, `process_launch()`
- `process_switch(newstate)`, `process_yield()`, `process_preempt()`
- `process_wait(list*)`, `process_wakeup[_all](list*)`, `process_wakeup_parent(list*)`
- `process_exit(code)`, `process_reap(pid)`, `process_reap_all()`, `process_kill(pid)`
- `clock_init()`, `clock_wait(ms)`, `clock_read()`, `clock_diff()`
- Syscalls: `sys_process_{yield, sleep, run, wrun, exec, fork, wait, reap, kill, self, parent, stats, heap}`

## Detailed Function Reference

All functions below are defined in `kernel/process.h` and implemented in `kernel/process.c` unless otherwise noted.

- **process_init()**
  - Initializes process subsystem and creates the initial `current` process with its own page table and stacks.
  - Loads and enables paging for the initial process.
  - Sets `current->state = READY` so it can be scheduled.
  - Call once during boot from `kernel/main.c`.

- **process_create() -> struct process***
  - Allocates a new `struct process`, a fresh page table, and a kernel stack.
  - Initializes a small user data/stack region, resets the kernel/user stacks to start at `PROCESS_ENTRY_POINT`.
  - Assigns a unique `pid`, sets state to `READY`, clears `ktable`.
  - Returns the process pointer; the process is not scheduled until `process_launch()` or it becomes `current` after a switch.

- **process_delete(struct process *p)**
  - Closes all open kernel objects in `p->ktable`, deletes the page table, frees kernel stack and PCB memory, and clears `process_table[pid]`.
  - Use only for processes that are not on any run/wait list (typically in reaping/cleanup).

- **process_launch(struct process *p)**
  - Enqueues `p` on the `ready_list` for future scheduling.
  - Non-blocking. No immediate context switch occurs.

- **process_pass_arguments(struct process *p, int argc, char **argv)**
  - Places argument strings and pointers onto the new process’s user stack and sets the initial `ESP` in the saved user context to match.
  - Expected to be called after loading an image (ELF) and before launching/executing it.

- **process_inherit(struct process *parent, struct process *child)**
  - Duplicates the parent’s open descriptors into the child (`ktable` entries copied using `kobject_copy`).
  - Sets `child->ppid = parent->pid`.

- **process_selective_inherit(struct process *parent, struct process *child, int *fds, int fd_len)**
  - Copies only selected parent descriptors into specified child slots. If `fds[i] == -1`, the child slot `i` is left empty.
  - Sets `child->ppid = parent->pid`.

- **process_stack_reset(struct process *p, unsigned size)**
  - Resizes the user stack to `size` bytes (growing/shrinking mappings) and zeros the region.

- **process_kstack_reset(struct process *p, unsigned entry_point)**
  - Resets the saved user context on the kernel stack so that, upon first run, execution begins at `entry_point` in user mode with interrupts enabled and user segments loaded.
  - Sets `p->state = CRADLE` to indicate it has not yet run.

- **process_kstack_copy(struct process *parent, struct process *child)**
  - Copies the saved user context from parent’s kernel stack to child’s, fixes frame pointers/return, and sets `EAX=0` so the child sees a zero return (fork semantics).

- **process_data_size_set(struct process *p, unsigned size) -> int**
  - Adjusts the user data segment size by allocating/freeing user pages starting at `PROCESS_ENTRY_POINT`.
  - Rounds up to page size, refreshes TLB, returns 0 on success.

- **process_stack_size_set(struct process *p, unsigned size) -> int**
  - Adjusts the user stack size (growing downward from high memory) by allocating/freeing pages and refreshing the TLB.
  - Returns 0 on success.

- **process_available_fd(struct process *p) -> int**
  - Scans `p->ktable` for the lowest available descriptor index.
  - Returns fd index or -1 if table full.

- **process_object_max(struct process *p) -> int**
  - Scans `p->ktable` from the end to find the highest in-use descriptor index.
  - Returns index or -1 if none open.

- **process_yield()**
  - Cooperative yield: if the process system is initialized, saves context and moves `current` to `READY`, then schedules the next runnable process.
  - Non-returning until this process is scheduled again.

- **process_preempt()**
  - If `allow_preempt` is non-zero and `ready_list` is non-empty, performs a context switch as if yielding.
  - Called from timer path when preemption is enabled.

- **process_exit(int code)**
  - Sets `current->exitcode = code`, `exitreason = PROCESS_EXIT_NORMAL`, wakes a waiting parent (if any), and transitions to `GRAVE` for later reaping.
  - Never returns.

- **process_dump(struct process *p)**
  - Debug helper: prints saved register and stack state of `p` based on the interrupt stack layout.

- **process_wait(struct list *q)**
  - Puts `current` onto wait queue `q` and blocks via a context switch to `BLOCKED` state.
  - Returns only when woken by one of the wakeup functions.

- **process_wakeup(struct list *q)**
  - Removes one process from `q`, sets it to `READY`, and enqueues it on `ready_list`.

- **process_wakeup_all(struct list *q)**
  - Moves all processes from `q` to the `READY` queue.

- **process_wakeup_parent(struct list *q)**
  - Special wake for parents waiting in `grave_watcher_list`: scans the list for the parent of `current` (or for a specific child pid match) and readies it.

- **process_reap_all()**
  - Deletes all processes from `grave_list` by calling `process_delete()` for each. Use to bulk-clean exited processes.

- **process_kill(uint32_t pid) -> int**
  - Finds the process by `pid` and marks it killed (exitreason `KILLED`), moving it to `GRAVE`. If killing `current`, switches immediately.
  - Returns 0 on success, 1 on invalid pid or not found.

- **process_wait_child(uint32_t pid, struct process_info *info, int timeout) -> int**
  - Waits for any child (pid=0) or a specific child to exit.
  - If a matching child is in `grave_list`, fills `info` with `exitcode`, `exitreason`, `pid` and returns that pid immediately.
  - Otherwise, sets `current->waiting_for_child_pid`, blocks on `grave_watcher_list`, and wakes when a matching child exits or `timeout` expires.
  - Timeout semantics: returns 0 on timeout; negative return only if `info` is null.

- **process_reap(uint32_t pid) -> int**
  - Removes a specific exited process from `grave_list` and deletes it.
  - Returns 0 on success, 1 if not found.

- **process_stats(int pid, struct process_stats *stat) -> int**
  - Copies statistics snapshot from target process into `stat`. Returns 0 on success, 1 on invalid pid/nonexistent process.

- **extern struct process *current**
  - Points to the process that is currently running on the CPU. Valid only with interrupts disabled or under appropriate synchronization in interrupt context.

## References

- `kernel/process.h`, `kernel/process.c`
- `kernel/clock.c`
- `kernel/interrupt.c`
- `kernel/syscall_handler.c`
- `kernel/main.c`
