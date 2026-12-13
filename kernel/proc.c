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

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

// Lee el tick actual del reloj sin adquirir tickslock para evitar interbloqueos en trazas
static uint
current_ticks(void)
{
  return *(volatile uint *)&ticks;
}

// Devuelve el nombre textual de la politica de planificacion activa
static char *
sched_policy_name(void)
{
#ifdef SCHED_MLFQ
  return "MLFQ";
#else
  return "RR";
#endif
}

// Devuelve el nombre de la cola en MLFQ (o NONE si no aplica) y NA cuando se compila con RR
static char *
queue_name(int level)
{
#ifdef SCHED_MLFQ
  if (level == 0)
    return "Q0";
  if (level == 1)
    return "Q1";
  if (level == 2)
    return "Q2";
  return "NONE";
#else
  (void)level;
  return "NA";
#endif
}

// Imprime un evento detallado de planificacion cuando la opcion TRACE=1 esta activa
static void
trace_event(int pid, char *event, char *from_q, char *to_q, int used, char *reason)
{
#if TRACE_ENABLED
  printk("tick=%u policy=%s pid=%d event=%s from=%s to=%s used=%d reason=%s\n",
         current_ticks(), sched_policy_name(), pid, event, from_q, to_q, used, reason);
#else
  (void)pid;
  (void)event;
  (void)from_q;
  (void)to_q;
  (void)used;
  (void)reason;
#endif
}

#ifdef SCHED_MLFQ
// Cola circular FIFO para mantener el orden Round Robin dentro de cada nivel
struct ready_queue {
  struct proc *procs[NPROC];
  int head;
  int tail;
  int count;
};

static struct ready_queue ready_queues[MLFQ_LEVELS];
static const int queue_quantum[MLFQ_LEVELS] = {
  MLFQ_Q0_QUANTUM,
  MLFQ_Q1_QUANTUM,
  MLFQ_Q2_QUANTUM
};
static struct spinlock mlfq_lock;
static int boost_pending = 0;

// Agrega un proceso listo al final de la cola indicada
static void
queue_push_back(int level, struct proc *p)
{
  if (p->in_queue)
    return;
  struct ready_queue *q = &ready_queues[level];
  q->procs[q->tail] = p;
  q->tail = (q->tail + 1) % NPROC;
  q->count++;
  p->in_queue = 1;
}

// Agrega un proceso al frente de su cola cuando es desplazado por mayor prioridad
static void
queue_push_front(int level, struct proc *p)
{
  if (p->in_queue)
    return;
  struct ready_queue *q = &ready_queues[level];
  q->head = (q->head - 1 + NPROC) % NPROC;
  q->procs[q->head] = p;
  q->count++;
  p->in_queue = 1;
}

// Extrae y devuelve el primer proceso listo de la cola indicada
static struct proc *
queue_pop_front(int level)
{
  struct ready_queue *q = &ready_queues[level];
  if (q->count == 0)
    return 0;
  struct proc *p = q->procs[q->head];
  q->head = (q->head + 1) % NPROC;
  q->count--;
  p->in_queue = 0;
  return p;
}

// Revisa si hay algun proceso listo en una cola con mayor prioridad que el nivel actual
static int
has_higher_priority_ready(int current_level)
{
  for (int level = 0; level < current_level; level++) {
    if (ready_queues[level].count > 0)
      return 1;
  }
  return 0;
}

// Reconstruye Q0 concatenando Q0, Q1, Q2 y al final el proceso que estaba en ejecucion
static void
mlfq_apply_boost(struct proc *running_proc)
{
  struct ready_queue *q0 = &ready_queues[0];

  // Reiniciar consumo de los procesos que ya estaban listos en Q0 conservando su orden
  for (int i = 0; i < q0->count; i++) {
    int idx = (q0->head + i) % NPROC;
    struct proc *qp = q0->procs[idx];
    int old_used = qp->ticks_used;
    qp->queue_level = 0;
    qp->ticks_used = 0;
    trace_event(qp->pid, "BOOST", "Q0", "Q0", old_used, "BOOST");
  }

  // Mover en orden los procesos listos de Q1 y Q2 hacia el final de Q0
  for (int level = 1; level < MLFQ_LEVELS; level++) {
    struct proc *p;
    while ((p = queue_pop_front(level)) != 0) {
      int old_used = p->ticks_used;
      p->queue_level = 0;
      p->ticks_used = 0;
      queue_push_back(0, p);
      trace_event(p->pid, "BOOST", queue_name(level), "Q0", old_used, "BOOST");
    }
  }

  // Ubicar al final de Q0 al proceso que estaba ejecutandose
  if (running_proc != 0) {
    int old_level = running_proc->queue_level;
    int old_used = running_proc->ticks_used;
    running_proc->queue_level = 0;
    running_proc->ticks_used = 0;
    queue_push_back(0, running_proc);
    trace_event(running_proc->pid, "BOOST", queue_name(old_level), "Q0", old_used, "BOOST");
  }

  boost_pending = 0;
}

// Marca que se cumplieron 100 ticks del sistema para ejecutar la recuperacion global
void
mlfq_request_boost(void)
{
  acquire(&mlfq_lock);
  boost_pending = 1;
  release(&mlfq_lock);
}

// Actualiza el consumo de CPU, descensos, recuperacion global y desalojos en cada tick
void
mlfq_timer_tick(void)
{
  struct proc *p = myproc();

  // Si la interrupcion ocurrio sin proceso en ejecucion, aplicar recuperacion si esta pendiente
  if (p == 0) {
    acquire(&mlfq_lock);
    if (boost_pending)
      mlfq_apply_boost(0);
    release(&mlfq_lock);
    return;
  }

  int need_sched = 0;

  acquire(&p->lock);
  acquire(&mlfq_lock);

  // Contabilizar un tick de consumo unicamente al proceso en ejecucion
  p->ticks_used++;

  if (boost_pending) {
    // Si coincide vencimiento de quantum y recuperacion, se aplica la recuperacion sin descender
    trace_event(p->pid, "CPU_OUT", queue_name(p->queue_level), "Q0", p->ticks_used, "BOOST");
    p->state = RUNNABLE;
    mlfq_apply_boost(p);
    need_sched = 1;
  } else if (p->ticks_used >= queue_quantum[p->queue_level]) {
    // Al agotar el presupuesto del nivel, baja a la siguiente cola (o rota en Q2) con consumo cero
    int old_level = p->queue_level;
    int used = p->ticks_used;
    if (p->queue_level < MLFQ_LEVELS - 1) {
      p->queue_level++;
      trace_event(p->pid, "CPU_OUT", queue_name(old_level), queue_name(p->queue_level), used, "QUANTUM");
      trace_event(p->pid, "DEMOTE", queue_name(old_level), queue_name(p->queue_level), used, "QUANTUM");
    } else {
      trace_event(p->pid, "CPU_OUT", "Q2", "Q2", used, "QUANTUM");
      trace_event(p->pid, "ROTATE", "Q2", "Q2", used, "QUANTUM");
    }
    p->ticks_used = 0;
    p->state = RUNNABLE;
    queue_push_back(p->queue_level, p);
    need_sched = 1;
  } else if (has_higher_priority_ready(p->queue_level)) {
    // Desalojo por prioridad superior: conserva nivel y consumo y queda al frente de su cola
    trace_event(p->pid, "CPU_OUT", queue_name(p->queue_level), queue_name(p->queue_level), p->ticks_used, "PREEMPT");
    p->state = RUNNABLE;
    queue_push_front(p->queue_level, p);
    need_sched = 1;
  }

  release(&mlfq_lock);

  if (need_sched)
    sched();

  release(&p->lock);
}
#endif

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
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

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
#ifdef SCHED_MLFQ
  initlock(&mlfq_lock, "mlfq");
  for (int i = 0; i < MLFQ_LEVELS; i++) {
    ready_queues[i].head = 0;
    ready_queues[i].tail = 0;
    ready_queues[i].count = 0;
  }
  boost_pending = 0;
#endif
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
    p->queue_level = 0;
    p->ticks_used = 0;
    p->in_queue = 0;
    p->t_creacion = 0;
    p->t_terminacion = 0;
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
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

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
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
  p->ticks_used = 0;
  p->t_creacion = 0;
  p->t_terminacion = 0;
#ifdef SCHED_MLFQ
  acquire(&mlfq_lock);
  p->queue_level = 0;
  p->ticks_used = 0;
  p->in_queue = 0;
  release(&mlfq_lock);
#endif

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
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
  p->ticks_used = 0;
  p->t_creacion = 0;
  p->t_terminacion = 0;
#ifdef SCHED_MLFQ
  acquire(&mlfq_lock);
  p->queue_level = 0;
  p->ticks_used = 0;
  p->in_queue = 0;
  release(&mlfq_lock);
#endif
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  p->cwd = namei("/");

  p->t_creacion = current_ticks();
  p->state = RUNNABLE;
#ifdef SCHED_MLFQ
  // El primer proceso ingresa al final de Q0 con consumo cero
  acquire(&mlfq_lock);
  p->queue_level = 0;
  p->ticks_used = 0;
  queue_push_back(0, p);
  release(&mlfq_lock);
#endif
  trace_event(p->pid, "CREATE", queue_name(-1), queue_name(0), 0, "INIT");

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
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

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
  // Registrar el tick en que el hijo queda creado correctamente antes de su primera ejecucion
  np->t_creacion = current_ticks();
  np->ticks_used = 0;
  np->state = RUNNABLE;
#ifdef SCHED_MLFQ
  // Todo hijo creado con fork ingresa al final de Q0 sin heredar prioridad ni consumo
  acquire(&mlfq_lock);
  np->queue_level = 0;
  np->ticks_used = 0;
  queue_push_back(0, np);
  release(&mlfq_lock);
#endif
  trace_event(np->pid, "CREATE", queue_name(-1), queue_name(0), 0, "FORK");
  release(&np->lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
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

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  // Deshabilitar interrupciones brevemente para registrar salida y resumen en el mismo tick exacto
  push_off();
  p->t_terminacion = current_ticks();
  uint tiempo_sistema = p->t_terminacion - p->t_creacion;
  trace_event(p->pid, "CPU_OUT", queue_name(p->queue_level), queue_name(-1), p->ticks_used, "EXIT");
  trace_event(p->pid, "EXIT", queue_name(p->queue_level), queue_name(-1), p->ticks_used, "EXIT");
  // Imprimir resumen de medicion disponible tanto con TRACE=0 como con TRACE=1
  printk("metric policy=%s pid=%d name=%s t_creacion=%u t_terminacion=%u tiempo_sistema=%u\n",
         sched_policy_name(), p->pid, p->name, p->t_creacion, p->t_terminacion, tiempo_sistema);
  pop_off();

  // Close all open files.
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

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Found one.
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

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); //DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

  c->proc = 0;
  for (;;) {
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
    intr_on();
    intr_off();

#ifdef SCHED_MLFQ
    // Seleccionar siempre el primer proceso de la cola no vacia de mayor prioridad
    acquire(&mlfq_lock);
    if (boost_pending)
      mlfq_apply_boost(0);
    p = 0;
    for (int level = 0; level < MLFQ_LEVELS; level++) {
      p = queue_pop_front(level);
      if (p != 0)
        break;
    }
    release(&mlfq_lock);

    if (p != 0) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        p->state = RUNNING;
        c->proc = p;
        trace_event(p->pid, "DISPATCH", queue_name(p->queue_level), queue_name(p->queue_level), p->ticks_used, "SCHEDULE");
        swtch(&c->context, &p->context);

        mycpu()->intena = 0;
        c->proc = 0;
      }
      release(&p->lock);
    } else {
      asm volatile("wfi");
    }
#else
    int found = 0;
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        // Switch to chosen process.  It is the process's job
        // to release its lock and then reacquire it
        // before jumping back to us.
        p->state = RUNNING;
        p->ticks_used = 0;
        c->proc = p;
        trace_event(p->pid, "DISPATCH", "NA", "NA", 0, "SCHEDULE");
        swtch(&c->context, &p->context);

        // Don't re-enable interrupts on release.
        mycpu()->intena = 0;

        // Process is done running for now.
        // It should have changed its p->state before coming back.
        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }
    if (found == 0) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
    }
#endif
  }
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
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

// Give up the CPU for one scheduling round.
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->state = RUNNABLE;
#ifdef SCHED_MLFQ
  // Cesion voluntaria: conserva nivel y consumo acumulado y vuelve al final de su cola
  trace_event(p->pid, "CPU_OUT", queue_name(p->queue_level), queue_name(p->queue_level), p->ticks_used, "YIELD");
  acquire(&mlfq_lock);
  queue_push_back(p->queue_level, p);
  release(&mlfq_lock);
#else
  // En RR registra la salida de CPU al completar su turno de 1 tick
  trace_event(p->pid, "CPU_OUT", "NA", "NA", p->ticks_used, "QUANTUM");
  p->ticks_used = 0;
#endif
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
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

// Put the thread to sleep.  Assumes sleep_prepare() was called before.
// If the channel registered by sleep_prepare() has been woken up in
// the meantime, do not go to sleep, and instead return immediately.
void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (p->chan != 0) {
    p->state = SLEEPING;
    // Registrar salida de CPU y bloqueo conservando nivel y consumo acumulado
    trace_event(p->pid, "CPU_OUT", queue_name(p->queue_level), queue_name(p->queue_level), p->ticks_used, "SLEEP");
    trace_event(p->pid, "SLEEP", queue_name(p->queue_level), queue_name(p->queue_level), p->ticks_used, "BLOCK");
    sched();
  }
  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->chan == chan) {
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNING.
      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
#ifdef SCHED_MLFQ
        // Al despertar vuelve al final de su misma cola conservando su presupuesto restante
        acquire(&mlfq_lock);
        queue_push_back(p->queue_level, p);
        release(&mlfq_lock);
#endif
        trace_event(p->pid, "WAKEUP", queue_name(p->queue_level), queue_name(p->queue_level), p->ticks_used, "WAKEUP");
      }
    }
    release(&p->lock);
  }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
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
        // Wake process from sleep().
        p->state = RUNNABLE;
#ifdef SCHED_MLFQ
        acquire(&mlfq_lock);
        queue_push_back(p->queue_level, p);
        release(&mlfq_lock);
#endif
        trace_event(p->pid, "WAKEUP", queue_name(p->queue_level), queue_name(p->queue_level), p->ticks_used, "KILL");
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

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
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

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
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

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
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
