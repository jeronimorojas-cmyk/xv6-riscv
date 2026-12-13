#define NPROC       64                // maximum number of processes
#define NCPU        8                 // maximum number of CPUs
#define NOFILE      16                // open files per process
#define NFILE       100               // open files per system
#define NINODE      50                // maximum number of active i-nodes
#define NDEV        10                // maximum major device number
#define ROOTDEV     1                 // device number of file system root disk
#define MAXARG      32                // max exec arguments
#define MAXOPBLOCKS 10                // max # of blocks any FS op writes
#define LOGBLOCKS   (MAXOPBLOCKS * 3) // max data blocks in on-disk log
#define NBUF        (MAXOPBLOCKS * 3) // size of disk block cache
#define FSSIZE      2000              // size of file system in blocks
#define MAXPATH     128               // maximum file path name
#define USERSTACK   1                 // user stack pages
#define MLFQ_LEVELS      3            // numero de colas de prioridad en MLFQ
#define MLFQ_Q0_QUANTUM  5            // quantum en ticks de CPU para Q0 (alta)
#define MLFQ_Q1_QUANTUM  10           // quantum en ticks de CPU para Q1 (media)
#define MLFQ_Q2_QUANTUM  15           // quantum en ticks de CPU para Q2 (baja)
#define MLFQ_BOOST_TICKS 100          // periodo en ticks del reloj para recuperacion global
#ifndef TRACE_ENABLED
#define TRACE_ENABLED    0            // estado por defecto de las trazas detalladas
#endif
