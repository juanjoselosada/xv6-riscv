#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

struct spinlock wait_lock;
static uint
sched_now(void)
{
  return ticks;
}

static char *
queue_name(int level)
{
#ifdef SCHEDULER_MLFQ
  switch (level) {
  case MLFQ_Q0:
    return "Q0";
  case MLFQ_Q1:
    return "Q1";
  case MLFQ_Q2:
    return "Q2";
  }
#endif
  return "N/A";
}

#ifdef TRACE
static void
sched_trace(struct proc *p, char *event, char *from, char *to, int used, char *reason)
{
#ifdef SCHEDULER_MLFQ
  printk("tick=%d policy=MLFQ pid=%d event=%s from=%s to=%s used=%d reason=%s\n",
         sched_now(), p->pid, event, from, to, used, reason);
#else
  printk("tick=%d policy=RR pid=%d event=%s from=N/A to=N/A used=%d reason=%s\n",
         sched_now(), p->pid, event, used, reason);
#endif
}
#else
static void
sched_trace(struct proc *p, char *event, char *from, char *to, int used, char *reason)
{
  (void)p;
  (void)event;
  (void)from;
  (void)to;
  (void)used;
  (void)reason;
}
#endif

#ifdef SCHEDULER_MLFQ

struct mlfq_queue {
  struct proc *items[NPROC];
  int head;
  int tail;
  int count;
};

static struct spinlock mlfq_lock;
static struct mlfq_queue mlfq_queues[MLFQ_LEVEL_COUNT];

static uint mlfq_last_boost_tick;

static int
mlfq_quantum(enum mlfqlevel level)
{
  switch (level) {
  case MLFQ_Q0:
    return MLFQ_QUANTUM_Q0;
  case MLFQ_Q1:
    return MLFQ_QUANTUM_Q1;
  case MLFQ_Q2:
    return MLFQ_QUANTUM_Q2;
  default:
    panic("mlfq level");
  }
}

static void
mlfq_enqueue_tail(struct proc *p)
{
  struct mlfq_queue *q;

  if (!holding(&p->lock))
    panic("mlfq tail lock");
  if (p->mlfq_level < MLFQ_Q0 || p->mlfq_level > MLFQ_Q2)
    panic("mlfq tail level");

  acquire(&mlfq_lock);
  q = &mlfq_queues[p->mlfq_level];

  if (q->count == NPROC)
    panic("mlfq tail full");

  q->items[q->tail] = p;
  q->tail = (q->tail + 1) % NPROC;
  q->count++;

  release(&mlfq_lock);
}

static void
mlfq_enqueue_front(struct proc *p)
{
  struct mlfq_queue *q;

  if (!holding(&p->lock))
    panic("mlfq front lock");
  if (p->mlfq_level < MLFQ_Q0 || p->mlfq_level > MLFQ_Q2)
    panic("mlfq front level");

  acquire(&mlfq_lock);
  q = &mlfq_queues[p->mlfq_level];

  if (q->count == NPROC)
    panic("mlfq front full");

  q->head = (q->head + NPROC - 1) % NPROC;
  q->items[q->head] = p;
  q->count++;

  release(&mlfq_lock);
}

static struct proc *
mlfq_dequeue(void)
{
  struct proc *p = 0;

  acquire(&mlfq_lock);

  for (int level = MLFQ_Q0; level <= MLFQ_Q2; level++) {
    struct mlfq_queue *q = &mlfq_queues[level];

    if (q->count == 0)
      continue;

    p = q->items[q->head];
    q->items[q->head] = 0;
    q->head = (q->head + 1) % NPROC;
    q->count--;
    break;
  }

  release(&mlfq_lock);
  return p;
}

static int
mlfq_boost_due(void)
{
  uint now;
  int due = 0;

  acquire(&tickslock);
  now = ticks;
  release(&tickslock);

  if (now == 0 || now % MLFQ_BOOST_INTERVAL != 0)
    return 0;

  acquire(&mlfq_lock);
  if (mlfq_last_boost_tick != now) {
    mlfq_last_boost_tick = now;
    due = 1;
  }
  release(&mlfq_lock);
  return due;
}

static void
mlfq_boost_ready_processes(void)
{
  struct proc *ready[NPROC];
  struct proc *qproc;
  int n = 0;

  acquire(&mlfq_lock);
  for (int level = MLFQ_Q0; level <= MLFQ_Q2; level++) {
    struct mlfq_queue *q = &mlfq_queues[level];

    while (q->count > 0) {
      qproc = q->items[q->head];
      q->items[q->head] = 0;
      q->head = (q->head + 1) % NPROC;
      q->count--;
      if (n >= NPROC)
        panic("mlfq boost full");
      ready[n++] = qproc;
    }
    q->head = 0;
    q->tail = 0;
  }
  release(&mlfq_lock);

  for (int i = 0; i < n; i++) {
    qproc = ready[i];
    acquire(&qproc->lock);
    if (qproc->state == RUNNABLE) {
      char *from = queue_name(qproc->mlfq_level);
      int used = qproc->mlfq_ticks_used;
      qproc->mlfq_level = MLFQ_Q0;
      qproc->mlfq_ticks_used = 0;
      mlfq_enqueue_tail(qproc);
      sched_trace(qproc, "BOOST", from, "Q0", used, "PERIODIC");
    }
    release(&qproc->lock);
  }
}

#endif

void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
#ifdef SCHEDULER_MLFQ
  initlock(&mlfq_lock, "mlfq");
  for (int level = MLFQ_Q0; level <= MLFQ_Q2; level++) {
    mlfq_queues[level].head = 0;
    mlfq_queues[level].tail = 0;
    mlfq_queues[level].count = 0;
  }
#endif
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->mlfq_level = MLFQ_Q0;
    p->mlfq_ticks_used = 0;
    p->t_creacion = 0;
    p->t_terminacion = 0;
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

int
cpuid()
{
  int id = r_tp();
  return id;
}

struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;
  p->mlfq_level = MLFQ_Q0;
  p->mlfq_ticks_used = 0;
  p->t_creacion = sched_now();
  p->t_terminacion = 0;
  sched_trace(p, "CREATE", "N/A", queue_name(p->mlfq_level), 0, "FORK");

  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

static void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->mlfq_level = MLFQ_Q0;
  p->mlfq_ticks_used = 0;
  p->t_creacion = 0;
  p->t_terminacion = 0;
  p->state = UNUSED;
}

pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  p->cwd = namei("/");

  p->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
  mlfq_enqueue_tail(p);
#endif

  release(&p->lock);
}

int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  if((np = allocproc()) == 0){
    return -1;
  }

  if(uvmcopy(p->pagetable, np->pagetable, p->sz) < 0){
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  *(np->trapframe) = *(p->trapframe);

  np->trapframe->a0 = 0;

  for(i = 0; i < NOFILE; i++)
    if(p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
  np->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
  mlfq_enqueue_tail(np);
#endif
  release(&np->lock);

  return pid;
}

void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  reparent(p);

  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;
  p->t_terminacion = sched_now();
#ifdef SCHEDULER_MLFQ
  printk("tick=%d policy=MLFQ pid=%d event=EXIT from=%s to=N/A used=%d reason=EXIT t_creacion=%d t_terminacion=%d tiempo_sistema=%d\n",
         p->t_terminacion, p->pid, queue_name(p->mlfq_level), p->mlfq_ticks_used,
         p->t_creacion, p->t_terminacion, p->t_terminacion - p->t_creacion);
#else
  printk("tick=%d policy=RR pid=%d event=EXIT from=N/A to=N/A used=%d reason=EXIT t_creacion=%d t_terminacion=%d tiempo_sistema=%d\n",
         p->t_terminacion, p->pid, p->mlfq_ticks_used,
         p->t_creacion, p->t_terminacion, p->t_terminacion - p->t_creacion);
#endif

  release(&wait_lock);

  sched();
  panic("zombie exit");
}

int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          pid = pp->pid;
          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&pp->xstate,
                      sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    sleep_prepare(p);
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

  c->proc = 0;
  for (;;) {
    intr_on();
    intr_off();

    int found = 0;

#ifdef SCHEDULER_MLFQ
    p = mlfq_dequeue();

    if (p != 0) {
      acquire(&p->lock);

      if (p->state != RUNNABLE)
        panic("mlfq not runnable");

      p->state = RUNNING;
      c->proc = p;
      sched_trace(p, "DISPATCH", queue_name(p->mlfq_level), queue_name(p->mlfq_level),
                  p->mlfq_ticks_used, "RUN");
      swtch(&c->context, &p->context);

      mycpu()->intena = 0;

      c->proc = 0;
      found = 1;

      release(&p->lock);
    }
#else
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        p->state = RUNNING;
        c->proc = p;
        sched_trace(p, "DISPATCH", "N/A", "N/A", 0, "RUN");
        swtch(&c->context, &p->context);

        mycpu()->intena = 0;

        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }
#endif

    if (found == 0) {
      asm volatile("wfi");
    }
  }
}

void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched RUNNING");
  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

void
yield(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  sched_trace(p, "YIELD", queue_name(p->mlfq_level), queue_name(p->mlfq_level),
              p->mlfq_ticks_used, "VOLUNTARY");
  p->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
  mlfq_enqueue_tail(p);
#endif
  sched();
  release(&p->lock);
}

#ifdef SCHEDULER_MLFQ
void
yield_tick(void)
{
  struct proc *p = myproc();
  int quantum;
  int boost;

  boost = mlfq_boost_due();

  acquire(&p->lock);

  char *from = queue_name(p->mlfq_level);
  p->mlfq_ticks_used++;
  int used = p->mlfq_ticks_used;
  p->state = RUNNABLE;

  if (boost) {
    mlfq_boost_ready_processes();
    p->mlfq_level = MLFQ_Q0;
    p->mlfq_ticks_used = 0;
    mlfq_enqueue_tail(p);
    sched_trace(p, "BOOST", from, "Q0", used, "PERIODIC");
  } else {
    quantum = mlfq_quantum(p->mlfq_level);

    if (used >= quantum) {
      int old = p->mlfq_level;
      if (p->mlfq_level == MLFQ_Q0)
        p->mlfq_level = MLFQ_Q1;
      else if (p->mlfq_level == MLFQ_Q1)
        p->mlfq_level = MLFQ_Q2;

      p->mlfq_ticks_used = 0;
      mlfq_enqueue_tail(p);
      if (old != p->mlfq_level)
        sched_trace(p, "DEMOTE", from, queue_name(p->mlfq_level), used, "QUANTUM");
      else
        sched_trace(p, "PREEMPT", from, queue_name(p->mlfq_level), used, "QUANTUM");
    } else {
      mlfq_enqueue_front(p);
      sched_trace(p, "PREEMPT", from, from, used, "TICK");
    }
  }

  sched();
  release(&p->lock);
}
#endif

void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  release(&p->lock);

  if (first) {
    first = 0;

    fsinit(ROOTDEV);

    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (chan == 0)
    panic("sleep_prepare: zero chan");
  p->chan = chan;
  release(&p->lock);
}

void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (p->chan != 0) {
    sched_trace(p, "SLEEP", queue_name(p->mlfq_level), queue_name(p->mlfq_level),
                p->mlfq_ticks_used, "BLOCK");
    p->state = SLEEPING;
    sched();
  }
  release(&p->lock);
}

void
wakeup(void *chan)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->chan == chan) {
      p->chan = 0;

      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
        mlfq_enqueue_tail(p);
#endif
        sched_trace(p, "WAKEUP", queue_name(p->mlfq_level), queue_name(p->mlfq_level),
                    p->mlfq_ticks_used, "WAKE");
      }
    }
    release(&p->lock);
  }
}

int
kkill(int pid)
{
  struct proc *p;

  if (pid == 0)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
        mlfq_enqueue_tail(p);
#endif
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

void
procdump(void)
{
  static char *states[] = {
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
  };
  struct proc *p;
  char *state;

  printk("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    printk("%d %s %s", p->pid, state, p->name);
    printk("\n");
  }
}
