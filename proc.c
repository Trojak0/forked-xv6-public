#include "types.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "mmu.h"
#include "x86.h"
#include "proc.h"
#include "spinlock.h"
#include "syscall.h"

struct {
  struct spinlock lock;
  struct proc proc[NPROC];
} ptable;

static struct proc *initproc;

int nextpid = 1;
extern void forkret(void);
extern void syscall_trapret(void);

static void wakeup1(void *chan);

void
pinit(void)
{
  initlock(&ptable.lock, "ptable");
}

//PAGEBREAK: 32
// Look in the process table for an UNUSED proc.
// If found, change state to EMBRYO and initialize
// state required to run in the kernel.
// Otherwise return 0.
static struct proc*
allocproc(void)
{
  struct proc *p;
  char *sp;

  acquire(&ptable.lock);

  for(p = ptable.proc; p < &ptable.proc[NPROC]; p++)
    if(p->state == UNUSED)
      goto found;

  release(&ptable.lock);
  return 0;

found:
  p->state = EMBRYO;
  p->signal_pending = 0;
  p->alarmticks = 0;
  p->insignal = 0;
  memset(p->sighandler, 0, sizeof(p->sighandler));
  p->pid = nextpid++;

  release(&ptable.lock);

  // Allocate kernel stack.
  if((p->kstack = kalloc()) == 0){
    p->state = UNUSED;
    return 0;
  }
  sp = p->kstack + KSTACKSIZE;

  // Leave room for trap frame.
  sp -= sizeof *p->tf;
  p->tf = (struct trapframe*)sp;

  // Set up new context to start executing at forkret,
  // which returns to trapret.
  sp -= sizeof(addr_t);
  *(addr_t*)sp = (addr_t)syscall_trapret;

  sp -= sizeof *p->context;
  p->context = (struct context*)sp;
  memset(p->context, 0, sizeof *p->context);
  p->context->rip = (addr_t)forkret;

  return p;
}

//PAGEBREAK: 32
// Set up first user process.
void
userinit(void)
{
  struct proc *p;
  extern char _binary_initcode_start[], _binary_initcode_size[];
  p = allocproc();

  initproc = p;
  if((p->pgdir = setupkvm()) == 0)
    panic("userinit: out of memory?");

  inituvm(p->pgdir, _binary_initcode_start,
          (addr_t)_binary_initcode_size);
  p->sz = PGSIZE * 2;
  memset(p->tf, 0, sizeof(*p->tf));

  p->tf->r11 = FL_IF;  // with SYSRET, EFLAGS is in R11
  p->tf->rsp = p->sz;
  p->tf->rcx = PGSIZE;  // with SYSRET, RIP is in RCX

  safestrcpy(p->name, "initcode", sizeof(p->name));
  p->cwd = namei("/");

  __sync_synchronize();
  p->state = RUNNABLE;
}

// Grow current process's memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int64 n)
{
  addr_t sz;

  sz = proc->sz;
  if(n > 0){
    if((sz = allocuvm(proc->pgdir, sz, sz + n)) == 0)
      return -1;
  } else if(n < 0){
    if((sz = deallocuvm(proc->pgdir, sz, sz + n)) == 0)
      return -1;
  }
  proc->sz = sz;
  switchuvm(proc);
  return 0;
}
//PAGEBREAK!

// Create a new process copying p as the parent.
// Sets up stack to return as if from system call.
// Caller must set state of returned proc to RUNNABLE.
int
fork(void)
{
  int i, pid;
  struct proc *np;

  // Allocate process.
  if((np = allocproc()) == 0)
    return -1;

  // Copy process state from p.
  if((np->pgdir = copyuvm(proc->pgdir, proc->sz)) == 0){
    kfree(np->kstack);
    np->kstack = 0;
    np->state = UNUSED;
    return -1;
  }
  np->sz = proc->sz;
  np->parent = proc;
  *np->tf = *proc->tf;

  // Clear %rax so that fork returns 0 in the child.
  np->tf->rax = 0;

  for(i = 0; i < NOFILE; i++)
    if(proc->ofile[i])
      np->ofile[i] = filedup(proc->ofile[i]);
  np->cwd = idup(proc->cwd);

  safestrcpy(np->name, proc->name, sizeof(proc->name));

  // Like Unix, the child inherits signal dispositions.
  memmove(np->sighandler, proc->sighandler, sizeof(np->sighandler));

  pid = np->pid;

  __sync_synchronize();
  np->state = RUNNABLE;

  return pid;
}

//PAGEBREAK!
// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait() to find out it exited.
void
exit(void)
{
  struct proc *p;
  int fd;

  if(proc == initproc)
    panic("init exiting");

  clear_fg();

  // Close all open files.
  for(fd = 0; fd < NOFILE; fd++){
    if(proc->ofile[fd]){
      fileclose(proc->ofile[fd]);
      proc->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(proc->cwd);
  end_op();
  proc->cwd = 0;

  acquire(&ptable.lock);

  // Parent might be sleeping in wait().
  wakeup1(proc->parent);

  // Pass abandoned children to init.
  for(p = ptable.proc; p < &ptable.proc[NPROC]; p++){
    if(p->parent == proc){
      p->parent = initproc;
      if(p->state == ZOMBIE)
        wakeup1(initproc);
    }
  }

  // Jump into the scheduler, never to return.
  proc->state = ZOMBIE;
  sched();
  panic("zombie exit");
}

//PAGEBREAK!
// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
wait(void)
{
  struct proc *p;
  int havekids, pid;

  acquire(&ptable.lock);
  for(;;){
    // Scan through table looking for exited children.
    havekids = 0;
    for(p = ptable.proc; p < &ptable.proc[NPROC]; p++){
      if(p->parent != proc)
        continue;
      havekids = 1;
      if(p->state == ZOMBIE){
        // Found one.
        pid = p->pid;
        kfree(p->kstack);
        p->kstack = 0;
        freevm(p->pgdir);
        p->pid = 0;
        p->parent = 0;
        p->name[0] = 0;
        p->killed = 0;
        p->state = UNUSED;
        release(&ptable.lock);
        return pid;
      }
    }

    // No point waiting if we don't have any children.
    if(!havekids || proc->killed){
      release(&ptable.lock);
      return -1;
    }

    // Wait for children to exit.  (See wakeup1 call in proc_exit.)
    sleep(proc, &ptable.lock);  //DOC: wait-sleep
  }
}

//PAGEBREAK: 42
// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run
//  - swtch to start running that process
//  - eventually that process transfers control
//      via swtch back to the scheduler.
void
scheduler(void)
{
  int i = 0;
  struct proc *p;
  int skipped = 0;
  for(;;){
    ++i;
    // Enable interrupts on this processor.
    sti();
    // Loop over process table looking for process to run.
    acquire(&ptable.lock);
    for(p = ptable.proc; p < &ptable.proc[NPROC]; p++){
      if(p->state != RUNNABLE) {
        skipped++;
        continue;
      }
      skipped = 0;

      // Switch to chosen process.  It is the process's job
      // to release ptable.lock and then reacquire it
      // before jumping back to us.
      proc = p;
      switchuvm(p);
      p->state = RUNNING;
      swtch(&cpu->scheduler, p->context);
      switchkvm();

      // Process is done running for now.
      // It should have changed its p->state before coming back.
      proc = 0;
    }
    release(&ptable.lock);
    if (skipped > NPROC) {
      hlt();
      skipped = 0;
    }
  }
}

// Enter scheduler.  Must hold only ptable.lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->ncli, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;


  if(!holding(&ptable.lock))
    panic("sched ptable.lock");
  if(cpu->ncli != 1)
    panic("sched locks");
  if(proc->state == RUNNING)
    panic("sched running");
  if(readeflags()&FL_IF)
    panic("sched interruptible");
  intena = cpu->intena;
  swtch(&proc->context, cpu->scheduler);
  cpu->intena = intena;
}

// Give up the CPU for one scheduling round.
void
yield(void)
{
  acquire(&ptable.lock);  //DOC: yieldlock
  proc->state = RUNNABLE;
  sched();
  release(&ptable.lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch here.  "Return" to user space.
void
forkret(void)
{
  static int first = 1;
  // Still holding ptable.lock from scheduler.
  release(&ptable.lock);

  if (first) {
    // Some initialization functions must be run in the context
    // of a regular process (e.g., they call sleep), and thus cannot
    // be run from main().
    first = 0;
    iinit(ROOTDEV);
    initlog(ROOTDEV);
  }

  // Return to "caller", actually trapret (see allocproc).
}

//PAGEBREAK!
// Atomically release lock and sleep on chan.
// Reacquires lock when awakened.
void
sleep(void *chan, struct spinlock *lk)
{
  if(proc == 0)
    panic("sleep");

  if(lk == 0)
    panic("sleep without lk");

  // Must acquire ptable.lock in order to
  // change p->state and then call sched.
  // Once we hold ptable.lock, we can be
  // guaranteed that we won't miss any wakeup
  // (wakeup runs with ptable.lock locked),
  // so it's okay to release lk.
  if(lk != &ptable.lock){  //DOC: sleeplock0
    acquire(&ptable.lock);  //DOC: sleeplock1
    release(lk);
  }

  // Go to sleep.
  proc->chan = chan;
  proc->state = SLEEPING;
  sched();

  // Tidy up.
  proc->chan = 0;

  // Reacquire original lock.
  if(lk != &ptable.lock){  //DOC: sleeplock2
    release(&ptable.lock);
    acquire(lk);
  }
}

//PAGEBREAK!
// Wake up all processes sleeping on chan.
// The ptable lock must be held.
static void
wakeup1(void *chan)
{
  struct proc *p;

  for(p = ptable.proc; p < &ptable.proc[NPROC]; p++)
    if(p->state == SLEEPING && p->chan == chan)
      p->state = RUNNABLE;
}

// Wake up all processes sleeping on chan.
void
wakeup(void *chan)
{
  acquire(&ptable.lock);
  wakeup1(chan);
  release(&ptable.lock);
}


// pid of the foreground process (the one Ctrl-C interrupts), 0 if none.
static int fgpid;

// Deliver SIGALRM to the calling process after secs seconds.
// alarm(0) cancels a pending alarm.
void
alarm(int secs)
{
  acquire(&tickslock);
  proc->alarmticks = secs > 0 ? ticks + secs * 100 : 0;   // 100 ticks/second
  release(&tickslock);
}

// Called from the timer interrupt (cpu 0, tickslock held):
// raise SIGALRM in every process whose alarm has expired.
void
check_alarms(void)
{
  struct proc *p;

  acquire(&ptable.lock);
  for(p = ptable.proc; p < &ptable.proc[NPROC]; p++){
    if(p->state == UNUSED || p->alarmticks == 0 || ticks < p->alarmticks)
      continue;
    p->alarmticks = 0;
    p->signal_pending |= 1 << SIGALRM;
    if(p->state == SLEEPING)
      p->state = RUNNABLE;
  }
  release(&ptable.lock);
}

// Set the disposition of signal signum: SIG_DFL, SIG_IGN or a handler.
void
signal(int signum, void (*handler)(int))
{
  if(signum <= 0 || signum >= NSIG || signum == SIGKILL)
    return;                       // SIGKILL can't be caught or ignored
  proc->sighandler[signum] = (addr_t)handler;
}

// The calling process becomes the foreground process.
void
fgproc(void)
{
  fgpid = proc->pid;
}

// Ctrl-C: send SIGINT to the foreground process, if there is one.
void
sigint_fg(void)
{
  if(fgpid > 0)
    kill(fgpid, SIGINT);
}

// Forget the foreground process when it exits.
void
clear_fg(void)
{
  if(fgpid == proc->pid)
    fgpid = 0;
}

// Machine code placed on the user stack as the handler's return address:
//   mov $SYS_sigret, %eax ; syscall
// (the same thing the user-space sigret() stub in usys.S does)
static uchar sigret_code[] = { 0xb8, SYS_sigret, 0, 0, 0, 0x0f, 0x05 };

// Arrange for the user handler of signal signum to run when the
// syscall described by tf returns to user mode. Returns 0 on failure.
static int
setup_handler(struct trapframe *tf, int signum)
{
  addr_t sp, code;

  // Save every user register; sys_sigret puts them back afterwards.
  proc->sigtf = *tf;

  // Build the handler's stack frame below the user's stack:
  //   [ ... interrupted frames ... ]
  //   [ 128-byte red zone, left untouched ]
  //   [ sigret machine code ]  <- code
  //   [ address of that code ] <- new %rsp (the handler's return address)
  sp = tf->rsp - 128;
  sp = (sp - sizeof(sigret_code)) & ~0xF;
  code = sp;
  if(copyout(proc->pgdir, code, sigret_code, sizeof(sigret_code)) < 0)
    return 0;
  sp -= 8;                        // after the push, %rsp % 16 == 8 like after a call
  if(copyout(proc->pgdir, sp, &code, sizeof(code)) < 0)
    return 0;

  // sysret takes %rip from %rcx; the handler runs in user mode only.
  tf->rcx = tf->rip = proc->sighandler[signum];
  tf->rsp = sp;
  tf->rdi = signum;               // handler's first argument
  proc->insignal = 1;
  return 1;
}

// Called before returning to user space from a system call (tf is the
// syscall's trap frame). Acts on at most one pending signal.
void
check_signals(struct trapframe *tf)
{
  int signum;
  addr_t h;

  if(proc == 0)
    return;
  if(proc->killed)
    exit();

  for(signum = 1; signum < NSIG; signum++){
    if(!(proc->signal_pending & (1 << signum)))
      continue;
    h = proc->sighandler[signum];
    if(signum == SIGKILL || h == SIG_DFL)
      exit();                     // default action: terminate
    if(h == SIG_IGN){
      proc->signal_pending &= ~(1 << signum);
      continue;
    }
    if(tf == 0 || proc->insignal)
      return;                     // run user handlers one at a time, on syscall return
    proc->signal_pending &= ~(1 << signum);
    if(!setup_handler(tf, signum))
      exit();                     // couldn't build the stack frame
    return;
  }
}

// sigret: the handler returned; restore the registers saved before it ran.
addr_t
sigret(void)
{
  if(!proc->insignal)
    return proc->tf->rax;         // not in a handler: nothing to undo
  *proc->tf = proc->sigtf;        // syscall_trapret pops these into the registers
  proc->insignal = 0;
  return proc->tf->rax;           // syscall() stores this into tf->rax again
}

// Signal the process with the given pid and signal
int
kill(int pid, int signal)
{
  struct proc *p;

  acquire(&ptable.lock);
  for(p = ptable.proc; p < &ptable.proc[NPROC]; p++) { 
    if(p->pid == pid){
      if(signal <= 0 || signal >= NSIG){
        release(&ptable.lock);
        return -1;
      }
      if(signal == SIGKILL)
        p->killed = 1;
      else if(p->sighandler[signal] == SIG_IGN){
        release(&ptable.lock);    // ignored: drop it right away
        return 0;
      } else
        p->signal_pending |= 1 << signal;

      // Wake process from sleep if necessary.
      if(p->state == SLEEPING)
        p->state = RUNNABLE;
      release(&ptable.lock);
      
      return 0;
    }
  }
  release(&ptable.lock);
  
  return -1;
}

//PAGEBREAK: 36
// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
  [UNUSED]    "unused",
  [EMBRYO]    "embryo",
  [SLEEPING]  "sleep ",
  [RUNNABLE]  "runble",
  [RUNNING]   "run   ",
  [ZOMBIE]    "zombie"
  };
  int i;
  struct proc *p;
  char *state;
  addr_t pc[10];

  for(p = ptable.proc; p < &ptable.proc[NPROC]; p++){
    if(p->state == UNUSED)
      continue;
    if(p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    cprintf("%d %s %s", p->pid, state, p->name);
    if(p->state == SLEEPING){
      getstackpcs((addr_t*)p->context->rbp+2, pc);
      for(i=0; i<10 && pc[i] != 0; i++)
        cprintf(" %p", pc[i]);
    }
    cprintf("\n");
  }
}
