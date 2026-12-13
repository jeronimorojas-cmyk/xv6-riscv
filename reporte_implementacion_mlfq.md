# Reporte de implementación y evaluación de MLFQ en XV6

## 1. Integrantes y Contribuciones

- **Luis Felipe Velasco Chilito** — Configuración de una CPU virtual por defecto, implementación de las colas y reglas de *MLFQ* en el kernel, selección del planificador (*SCHEDULER*) en el *Makefile*, ejecución de pruebas y captura de evidencias.
- **Jerónimo Rojas Imbachi** — Integración y calibración del programa de carga *mlfqtest*, instrumentación de trazabilidad (*TRACE*) y medición de tiempos en el kernel, análisis comparativo entre *MLFQ* y *Round Robin* (*RR*), y estructuración del reporte.

Ambos integrantes revisamos de manera conjunta el código modificado en el kernel y la interpretación de las trazas para la sustentación.

---

## 2. Entorno y alcance

Para el desarrollo de este proyecto partimos de una copia propia del repositorio oficial de **XV6 para RISC-V** (https://github.com/mit-pdos/xv6-riscv), alojada en nuestro repositorio grupal (*git@github.com:jeronimorojas-cmyk/xv6-riscv.git*). Sobre esta copia creamos y utilizamos la rama *MLFQ*, manteniendo intacta la rama original *riscv* como referencia base y conservando dentro de la misma rama *MLFQ* las dos políticas de planificación (*RR* y *MLFQ*) seleccionables al momento de compilar.

**Nota general sobre compilación limpia (*make clean*):** Antes de ejecutar cada operación de compilación o cambio de configuración (*SCHEDULER* o *TRACE*) mostrada a lo largo de este reporte, ejecutamos previamente *make clean*. Esto es necesario porque ambas opciones se definen mediante banderas de preprocesador en *CFLAGS*; limpiar los archivos objeto (*.o*) y la imagen *fs.img* anteriores obliga a recompilar todo el sistema desde cero con la política elegida y evita mezclar binarios de una corrida previa.

### 2.1. Commit original de referencia

Tomamos como punto de partida el siguiente commit del repositorio oficial de XV6 RISC-V:

- **Hash completo del commit base:** *fa2ddcb7ca87a77af579380a6eafd5aff163b44f*
- **Hash corto y mensaje:** *fa2ddcb* — *usertests: bound the zero-length pipe read regression test*
- **Rama de desarrollo del proyecto:** *MLFQ*

#### Evidencia: Verificación del commit base, repositorio remoto y rama *MLFQ*
![Verificación del commit base y rama MLFQ](imagenes/01_commit_base_y_rama_mlfq.png)

### 2.2. Entorno de trabajo y versiones de herramientas

Ejecutamos la compilación y emulación del sistema operativo en el siguiente equipo anfitrión:

- **Sistema operativo:** Ubuntu 26.04.1 LTS (*x86_64*)
- **Kernel anfitrión:** Linux *7.0.0-43-generic*
- **Procesador anfitrión:** AMD A10-5750M APU (4 núcleos físicos, arquitectura *x86_64*)
- **Memoria RAM:** 6.5 GiB
- **Emulador QEMU (*qemu-system-riscv64 --version*):** *QEMU emulator version 10.2.1 (Debian 1:10.2.1+ds-1ubuntu3.4)*
- **Compilador cruzado RISC-V (*riscv64-unknown-elf-gcc --version*):** *riscv64-unknown-elf-gcc (14.2.0+19) 14.2.0*

#### Evidencia: Características del entorno de trabajo anfitrión
![Características del entorno de trabajo anfitrión](imagenes/02_entorno_trabajo.png)

#### Evidencia: Versiones de QEMU y del compilador cruzado RISC-V
![Versiones de QEMU y del compilador cruzado RISC-V](imagenes/03_versiones_qemu_y_compilador.png)

### 2.3. Configuración de una única CPU virtual (*CPUS=1*) — Commit *c298cf4*

El XV6 original levanta por defecto 3 procesadores virtuales (*CPUS := 3* en el *Makefile*). Como primer cambio sobre nuestra rama (commit *c298cf4*, *poner 1 cpu por defecto*), modificamos ese valor predeterminado a *CPUS := 1* en [Makefile (líneas 203–205)](Makefile#L203-L205).

Hicimos esto para asegurarnos de que todos los procesos compitan realmente por **un solo procesador** (*-smp 1*). Si hubiera varias CPUs virtuales corriendo al mismo tiempo, los tres procesos hijos de la prueba se repartirían en distintos núcleos en paralelo y no veríamos con claridad cómo hacen fila ni cómo se turnan bajo *RR* y *MLFQ*.

---

## 3. Diseño e implementación del algoritmo MLFQ — Commit *f0e0cb6*

En el XV6 original, el planificador funciona con **Round Robin (RR)** simple: recorre la tabla de procesos buscando el siguiente en estado listo (*RUNNABLE*) y le entrega la CPU por **1 solo tick** de reloj antes de cambiar al siguiente.

En el commit *f0e0cb6* (*implementar MLFQ*) construimos el planificador **Multi-Level Feedback Queue (MLFQ)** modificando directamente los archivos donde XV6 ya maneja los procesos y el reloj, **sin crear archivos nuevos dentro de *kernel/***. Tomamos esta decisión porque toda la vida de un proceso ya ocurre en *kernel/proc.c* y los pulsos del reloj ocurren en *kernel/trap.c*, por lo que mantener la lógica ahí mismo hace el código mucho más fácil de seguir. Además, encerramos el código exclusivo de MLFQ dentro de bloques *#ifdef SCHED_MLFQ* para que, cuando se compile en modo *RR*, el sistema conserve intacto el comportamiento original de XV6.

### 3.1. Las tres colas de prioridad y los datos de cada proceso

Configuramos en [kernel/param.h (líneas 15–19)](kernel/param.h#L15-L19) las tres colas exigidas y el periodo de recuperación global:

| Cola | Prioridad | Constante en código | Quantum (presupuesto máximo en esa cola) |
| :---- | :---- | :---- | ----: |
| *Q0* (nivel 0) | Alta | *MLFQ_Q0_QUANTUM* | 5 ticks de CPU |
| *Q1* (nivel 1) | Media | *MLFQ_Q1_QUANTUM* | 10 ticks de CPU |
| *Q2* (nivel 2) | Baja | *MLFQ_Q2_QUANTUM* | 15 ticks de CPU |

También definimos *MLFQ_LEVELS = 3* y *MLFQ_BOOST_TICKS = 100* (cada 100 ticks del reloj general todos los procesos activos suben de nuevo a *Q0*).

Para que cada proceso recuerde en qué cola va y cuánto tiempo ha usado, agregamos en esta etapa tres campos a la estructura *struct proc* en [kernel/proc.h (líneas 104–106)](kernel/proc.h#L104-L106):
- *queue_level*: en qué cola está actualmente (*0* para *Q0*, *1* para *Q1* o *2* para *Q2*).
- *ticks_used*: cuántos ticks de CPU ha gastado dentro de su cola actual.
- *in_queue*: una marca (*0* o *1*) para saber si el proceso ya está metido en una cola de espera y evitar meterlo dos veces por error.

En [kernel/proc.c (líneas 84–98)](kernel/proc.c#L84-L98) representamos cada una de las tres colas como una **fila circular** (*struct ready_queue ready_queues[MLFQ_LEVELS]*) de tamaño fijo *NPROC* (64 procesos), protegida por un candado propio (*mlfq_lock*). Usamos arreglos circulares fijos porque dentro del kernel no conviene pedir memoria dinámica a cada rato y nos permiten hacer tres operaciones muy simples y rápidas:
- *queue_push_back(nivel, p)* ([kernel/proc.c, líneas 102–111](kernel/proc.c#L102-L111)): pone al proceso al **final** de la fila.
- *queue_push_front(nivel, p)* ([kernel/proc.c, líneas 115–124](kernel/proc.c#L115-L124)): pone al proceso al **frente** de la fila (útil cuando alguien de mayor prioridad lo interrumpe a mitad de turno).
- *queue_pop_front(nivel)* ([kernel/proc.c, líneas 128–138](kernel/proc.c#L128-L138)): saca al **primero** de la fila para darle la CPU.

### 3.2. Cómo entran los procesos y cómo se elige quién usa la CPU

- **Todo proceso nuevo entra a *Q0*:** Tanto el primer proceso del sistema en *userinit()* ([kernel/proc.c, líneas 498–505](kernel/proc.c#L498-L505)) como cualquier hijo nuevo creado con *fork* en *kfork()* ([kernel/proc.c, líneas 583–590](kernel/proc.c#L583-L590)) arrancan con *queue_level = 0* y *ticks_used = 0*, ubicándose al final de *Q0*. Así ningún hijo hereda castigos ni consumo acumulado de su padre.
- **Siempre gana la cola más alta disponible:** En *scheduler()* ([kernel/proc.c, líneas 745–772](kernel/proc.c#L745-L772)), el planificador revisa primero si hay alguien en *Q0*; solo si *Q0* está vacía mira *Q1*, y solo si *Q1* también está vacía mira *Q2*. De la primera cola que tenga procesos esperando, saca al primero de la fila con *queue_pop_front()* y lo pone a correr (*RUNNING*). Como dentro de cada cola sacamos del frente y metemos al final, los procesos del mismo nivel se turnan en orden **Round Robin**.

### 3.3. Conteo de ticks, agotamiento del quantum y bajada de cola

En el XV6 original, cada vez que suena el reloj (*which_dev == 2* en *usertrap()* y *kerneltrap()* dentro de [kernel/trap.c, líneas 85–92](kernel/trap.c#L85-L92) y [líneas 163–172](kernel/trap.c#L163-L172)), el proceso suelta inmediatamente la CPU llamando a *yield()*. En *MLFQ* cambiamos eso por nuestra función *mlfq_timer_tick()* ([kernel/proc.c, líneas 203–260](kernel/proc.c#L203-L260)), que hace lo siguiente en cada tick:

1. **Suma 1 tick solo al proceso que está usando la CPU** (*p->ticks_used++*). Los procesos que están esperando en una fila o dormidos no gastan su presupuesto.
2. **Revisa si ya gastó todo el quantum de su cola** (*5* ticks en *Q0*, *10* en *Q1* o *15* en *Q2*):
   - Si estaba en *Q0*, baja al final de *Q1*.
   - Si estaba en *Q1*, baja al final de *Q2*.
   - Si ya estaba en *Q2*, no puede bajar más: simplemente rota pasando al final de la misma *Q2*.
   - En los tres casos reinicia *p->ticks_used = 0*, pasa a estado listo (*RUNNABLE*) y entrega la CPU con *sched()* para que el planificador elija al siguiente.

### 3.4. Qué pasa cuando un proceso se duerme, despierta, cede la CPU o hace *exec*

- **Dormir (*sleep*):** Cuando un proceso espera por entrada/salida o por un hijo en [kernel/proc.c (líneas 906–919)](kernel/proc.c#L906-L919), ya estaba fuera de las colas porque lo habíamos sacado al darle la CPU. Simplemente pasa a estado *SLEEPING* y **guarda intactos** su cola (*queue_level*) y los ticks que llevaba gastados (*ticks_used*).
- **Despertar (*wakeup* y *kkill*):** Cuando el evento que esperaba ocurre en [kernel/proc.c (líneas 936–945 y 966–975)](kernel/proc.c#L936-L945), el proceso vuelve a estar listo (*RUNNABLE*) y lo metemos al final de **la misma cola donde estaba**, sin borrarle *ticks_used*. Así, al retomar la CPU, solo puede usar los ticks que le faltaban para completar su presupuesto.
- **Ceder voluntariamente la CPU (*yield*):** En [kernel/proc.c (líneas 834–852)](kernel/proc.c#L834-L852), igual que al despertar, conserva su cola y su consumo acumulado, ubicándose al final de su cola actual.
- **Cambiar de programa con *exec* (*kexec*):** Como *exec* en [kernel/exec.c](kernel/exec.c) carga otro programa dentro del mismo proceso sin crear uno nuevo, no tocamos *queue_level* ni *ticks_used*, conservando su prioridad y consumo tal como pide la guía.

### 3.5. Prevención de inanición: subida global a *Q0* cada 100 ticks (*priority boost*)

Si un proceso largo baja a *Q2* y siguen llegando procesos cortos a *Q0*, el de *Q2* podría quedarse esperando indefinidamente. Para evitarlo:

1. En *clockintr()* ([kernel/trap.c, líneas 186–190](kernel/trap.c#L186-L190)), cada vez que el reloj global del sistema llega a un múltiplo de 100 (*ticks % MLFQ_BOOST_TICKS == 0*), encendemos el aviso *boost_pending = 1* mediante *mlfq_request_boost()*.
2. Al atender ese tick en *mlfq_timer_tick()*, primero le contamos el tick al proceso que estaba corriendo (*p->ticks_used++*). Si justo en ese tick también se le acababa su quantum, **tiene prioridad el *boost***, así que no lo castigamos bajándolo de cola.
3. Llamamos a *mlfq_apply_boost()* ([kernel/proc.c, líneas 153–190](kernel/proc.c#L153-L190)), que rearma *Q0* en el orden exacto pedido:
   - Deja adelante a los procesos que ya estaban esperando en *Q0* (en su mismo orden), poniéndoles *ticks_used = 0*.
   - Mueve detrás, en orden, a todos los que esperaban en *Q1* y luego a los de *Q2*, subiéndolos a *Q0* con *ticks_used = 0*.
   - Pone de último en *Q0* al proceso que estaba usando la CPU (también con *ticks_used = 0*) y llama a *sched()* para elegir al nuevo primero de *Q0*.
   - Los procesos dormidos (*SLEEPING*) no están en ninguna cola de listos, así que **no participan** en esa subida y conservan sus datos hasta que despierten.

### 3.6. Desalojo cuando llega alguien de mayor prioridad

Si en un tick de reloj el proceso actual todavía tiene quantum disponible y tampoco toca *boost*, revisamos con *has_higher_priority_ready()* ([kernel/proc.c, líneas 142–149](kernel/proc.c#L142-L149)) si apareció algún proceso listo en una cola más alta que la suya (por ejemplo, el proceso actual corre en *Q2* y despertó un proceso en *Q0*). Si eso pasa:
- Le quitamos la CPU en ese tick.
- Conserva su cola y los ticks que llevaba usados, pero en vez de irse al final se guarda **al frente de su propia cola** mediante *queue_push_front()* ([kernel/proc.c, líneas 115–124](kernel/proc.c#L115-L124)) para terminar su turno pendiente apenas las colas superiores queden vacías.
- Si el proceso que llegó tiene la **misma** prioridad, no lo interrumpimos.

### 3.7. Resumen de archivos modificados para implementar MLFQ

Hasta el commit *f0e0cb6* modificamos únicamente los siguientes 7 archivos existentes del repositorio base (sin crear archivos nuevos en *kernel/*):

| Archivo | Estado | Qué cambiamos en esta etapa (*c298cf4* y *f0e0cb6*) |
| :---- | :---- | :---- |
| [Makefile](Makefile#L92-L104) | Modificado | Fijamos *CPUS := 1* por defecto ([líneas 203–205](Makefile#L203-L205)) y agregamos la variable *SCHEDULER* (*RR* o *MLFQ*) con validación de errores en tiempo de compilación. |
| [kernel/param.h](kernel/param.h#L15-L19) | Modificado | Definimos las 5 constantes del algoritmo (*MLFQ_LEVELS = 3*, quantums de *5*, *10* y *15* ticks, y *MLFQ_BOOST_TICKS = 100*). |
| [kernel/proc.h](kernel/proc.h#L104-L106) | Modificado | Añadimos a *struct proc* los tres campos de estado de MLFQ: *queue_level*, *ticks_used* e *in_queue*. |
| [kernel/defs.h](kernel/defs.h#L103-L106) | Modificado | Declaramos *mlfq_request_boost()* y *mlfq_timer_tick()* bajo *#ifdef SCHED_MLFQ* para que *trap.c* pueda invocarlas. |
| [kernel/main.c](kernel/main.c#L18-L24) | Modificado | Imprimimos al arrancar XV6 el planificador compilado (*RR* o *MLFQ* junto con sus parámetros). |
| [kernel/proc.c](kernel/proc.c#L82-L261) | Modificado | Implementamos las 3 colas circulares, la selección por prioridad en *scheduler()*, descensos, rotaciones, *boost*, desalojos y manejo de bloqueo/despertar. |
| [kernel/trap.c](kernel/trap.c#L85-L190) | Modificado | Conectamos la interrupción del reloj con *mlfq_timer_tick()* bajo *SCHED_MLFQ* (manteniendo *yield()* directo en *RR*) y la solicitud de *boost* cada 100 ticks en *clockintr()*. |

*(El programa de prueba en espacio de usuario y la instrumentación de trazabilidad y tiempos se incorporaron posteriormente en los commits de las secciones 5 y 6).*


---

## 4. Selección del planificador durante la compilación — Commit *f0e0cb6*

Dentro del mismo commit *f0e0cb6* configuramos el [Makefile (líneas 92–104)](Makefile#L92-L104) para elegir el planificador al momento de compilar mediante la variable *SCHEDULER*, sin tener que mover ni reemplazar archivos manualmente:

1. **Planificador por defecto (*RR*):** Si no se escribe *SCHEDULER=...* al ejecutar *make*, el *Makefile* asigna automáticamente *SCHEDULER := RR*.
2. **Banderas enviadas al compilador:**
   - *SCHEDULER=RR* agrega *-DSCHED_RR* a *CFLAGS*, dejando activa la planificación Round Robin original de XV6.
   - *SCHEDULER=MLFQ* agrega *-DSCHED_MLFQ* a *CFLAGS*, activando las tres colas y todas las reglas de MLFQ.
3. **Bloqueo ante valores mal escritos:** Si alguien escribe un valor distinto de *RR* o *MLFQ* (por ejemplo, *SCHEDULER=INVALIDO*), *make* detiene la construcción de inmediato con el mensaje de error configurado en el *Makefile*.
4. **Identificación al encender XV6:** En [kernel/main.c (líneas 18–24)](kernel/main.c#L18-L24) agregamos un mensaje en el arranque del kernel para mostrar qué política quedó activa:
   - En *MLFQ*: *scheduler: MLFQ (queues=3, Q0=5 ticks, Q1=10 ticks, Q2=15 ticks, boost=100 ticks)*
   - En *RR*: *scheduler: RR*

### Comandos de compilación y verificación ejecutados

#### Evidencia: Compilación y arranque seleccionando *SCHEDULER=MLFQ*
![Compilación y arranque con SCHEDULER MLFQ](imagenes/06_arranque_scheduler_mlfq.png)

#### Evidencia: Compilación y arranque seleccionando *SCHEDULER=RR*
![Compilación y arranque con SCHEDULER RR](imagenes/07_arranque_scheduler_rr.png)

#### Evidencia: Compilación y arranque con el planificador predeterminado (sin *SCHEDULER*)
![Compilación y arranque con el planificador predeterminado](imagenes/08_arranque_scheduler_por_defecto.png)

#### Evidencia: Rechazo en compilación ante un valor inválido de *SCHEDULER*
![Error de compilación ante un valor inválido de SCHEDULER](imagenes/09_error_scheduler_invalido.png)

---

## 5. Prueba de carga intensiva en CPU — Commit *8b7e1a8*

En el siguiente paso de desarrollo (commit *8b7e1a8*, *agregar test*) incorporamos el programa de usuario [user/mlfqtest.c](user/mlfqtest.c#L1-L65) proporcionado en la guía y lo añadimos como *\_mlfqtest* a la lista *UPROGS* del [Makefile (línea 182)](Makefile#L182) para incluirlo dentro del sistema de archivos *fs.img*:

| Archivo | Estado | Qué agregamos en esta etapa (*8b7e1a8*) |
| :---- | :---- | :---- |
| [user/mlfqtest.c](user/mlfqtest.c#L1-L65) | Nuevo | Programa de carga intensiva en CPU con tres procesos hijos sincronizados mediante tubería y proporción de trabajo *1 : 2 : 4*. |
| [Makefile](Makefile#L182) | Modificado | Registramos *\_mlfqtest* en *UPROGS* para compilar el programa e integrarlo en la imagen *fs.img*. |

### 5.1. Funcionamiento del programa *mlfqtest* y comportamiento esperado

1. El proceso padre crea una tubería (*pipe*) y lanza **tres procesos hijos** con *fork()*.
2. Cada hijo intenta leer 1 byte de la tubería antes de empezar su cálculo; como la tubería está vacía, los tres quedan esperando sincronizados antes de iniciar.
3. Una vez creados los tres hijos, el padre imprime sus datos y escribe 3 bytes de una sola vez (*write(gate[1], "xxx", 3)*), liberando a los tres hijos simultáneamente para que compitan por la única CPU virtual.
4. Cada hijo ejecuta un bucle intensivo de operaciones aritméticas en proporción **1 : 2 : 4** según el argumento *base* (*base*, *2 × base* y *4 × base* millones de iteraciones), mientras el padre espera con *wait(0)* la salida de los tres.

Bajo *MLFQ* se espera que los tres hijos entren a *Q0* con consumo cero, se turnen en orden Round Robin cuando comparten nivel, desciendan *Q0 → Q1 → Q2* al agotar los quantums de *5* y *10* ticks, roten en *Q2* cada *15* ticks y vuelvan a *Q0* cuando ocurra una recuperación global cada *100* ticks, mientras que bajo *RR* deben alternarse de 1 en 1 tick sin niveles de prioridad ni *boost*.

### 5.2. Verificación funcional inicial (*mlfqtest 100*)

Antes de instrumentar el kernel, probamos el programa [user/mlfqtest.c](user/mlfqtest.c#L1-L65) en la consola de XV6 con el parámetro inicial *mlfqtest 100*. El proceso padre imprimió los tres trabajos con sus *pid* (*4*, *5* y *6*) y unidades (*100*, *200* y *400*), los tres hijos ejecutaron sus cálculos concurrentemente bajo *MLFQ* sin bloqueos ni errores y el intérprete de comandos volvió a mostrar el indicador de consola (*prompt*) tras recoger sus terminaciones. Sin embargo, como el programa de usuario no puede ver los cambios internos de cola ni los ticks exactos en que nace y termina cada proceso, en la siguiente etapa instrumentamos el kernel para registrar trazas, calibrar el parámetro definitivo y medir tiempos.

#### Evidencia: Ejecución inicial de *mlfqtest 100* en la consola de XV6
![Ejecución de mlfqtest 100 en XV6](imagenes/10_ejecucion_mlfqtest_100.png)

---

## 6. Trazabilidad y medición — Commits *8f15062* y *365f2de*

### 6.1. Instrumentación del kernel y opción *TRACE* (commit *8f15062*)

Para observar desde adentro todas las decisiones del planificador y medir el tiempo exacto en el sistema sin depender de mensajes en espacio de usuario, realizamos el commit *8f15062* (*implementar trazabilidad*), modificando 6 archivos:

| Archivo | Qué agregamos en la etapa de trazabilidad (*8f15062*) |
| :---- | :---- |
| [Makefile](Makefile#L106-L118) | Incorporamos la variable *TRACE* (*0* por defecto, o *1* para activar trazas detalladas), validando valores inválidos y pasando *-DTRACE_ENABLED=0* o *-DTRACE_ENABLED=1* a *CFLAGS*. |
| [kernel/param.h](kernel/param.h#L20-L22) | Definimos *TRACE_ENABLED = 0* como respaldo predeterminado si no viene definido por compilación. |
| [kernel/main.c](kernel/main.c#L18-L24) | Ampliamos el mensaje de arranque para informar también si las trazas están activas (*trace=0* o *trace=1*). |
| [kernel/proc.h](kernel/proc.h#L107-L108) | Añadimos a *struct proc* los campos *t_creacion* y *t_terminacion* para medir el tiempo en el sistema de cada proceso. |
| [kernel/proc.c](kernel/proc.c#L29-L80) | Creamos *current_ticks()* ([líneas 30–34](kernel/proc.c#L30-L34)) y *trace_event()* ([líneas 67–80](kernel/proc.c#L67-L80)), insertamos los registros de eventos del ciclo de vida y añadimos en *kexit()* ([líneas 624–632](kernel/proc.c#L624-L632)) la impresión del resumen *metric* con *tiempo_sistema*. |
| [kernel/trap.c](kernel/trap.c#L85-L172) | En modo *RR* sumamos *ticks_used++* antes de *yield()* únicamente para que las trazas de *RR* muestren con claridad el consumo de *1* tick por turno sin alterar su política. |

Para evitar bloqueos (*deadlocks*) o corrupción de datos al registrar estos eventos dentro del kernel tomamos tres precauciones simples:
1. **Lectura segura del reloj (*current_ticks*, [kernel/proc.c, líneas 30–34](kernel/proc.c#L30-L34)):** Lee la variable global *ticks* como *volatile* sin volver a adquirir *tickslock*, evitando que el kernel se trabe cuando se imprime una traza durante una interrupción del temporizador que ya sostiene ese candado.
2. **Orden fijo de candados ([kernel/proc.c, líneas 218–259](kernel/proc.c#L218-L259)):** Siempre que se requieren ambos candados se adquiere primero *p->lock* y luego *mlfq_lock*, evitando interbloqueos y manteniendo consistentes las colas.
3. **Medición atómica al terminar (*kexit*, [kernel/proc.c, líneas 624–632](kernel/proc.c#L624-L632)):** Usamos *push_off()* y *pop_off()* durante un instante al capturar *t_terminacion* e imprimir la línea *metric* (que permanece activa tanto con *TRACE=1* como con *TRACE=0*), evitando que otro mensaje corte la línea a la mitad.

### 6.2. Formato y significado de las trazas

Cuando se compila con *TRACE=1*, *trace_event()* ([kernel/proc.c, líneas 67–80](kernel/proc.c#L67-L80)) imprime los eventos clave (*CREATE*, *DISPATCH*, *CPU_OUT*, *DEMOTE*, *ROTATE*, *BOOST*, *SLEEP*, *WAKEUP* y *EXIT*) con 8 campos (por ejemplo, la línea 323 de [evidencias/evidencia_mlfq.log](evidencias/evidencia_mlfq.log#L323)):

- **tick:** número del reloj global de XV6 desde el arranque (distinto de los ticks de CPU usados por un proceso).
- **policy:** planificador activo (*MLFQ* o *RR*).
- **pid:** identificador del proceso protagonista del evento.
- **event:** acción registrada en el kernel.
- **from / to:** cola anterior y nueva (*Q0*, *Q1*, *Q2* o *NONE* al crearse/salir; bajo *RR* muestra *NA* porque no aplican colas de prioridad).
- **used:** ticks de CPU consumidos por ese proceso en su nivel actual justo antes de reiniciarse (cuando aplica).
- **reason:** causa de la salida de CPU o cambio de estado (*INIT*, *FORK*, *SCHEDULE*, *QUANTUM*, *BOOST*, *PREEMPT*, *YIELD*, *SLEEP*, *BLOCK*, *WAKEUP*, *KILL* o *EXIT*).

### 6.3. Calibración a *base = 250*, activación y captura con *TRACE=1* (commit *365f2de*)

Al encender *TRACE=1* observamos que con *base = 100* el hijo más corto terminaba demasiado rápido y la ejecución completa era muy breve para apreciar con holgura todas las reglas junto con una recuperación global (*boost*). Fuimos aumentando el valor hasta fijar como **parámetro definitivo *base = 250*** (*mlfqtest 250*, que asigna *250*, *500* y *1000* unidades a los tres hijos). Con *base = 250* los tres hijos alcanzan *Q2*, rotan por quantum de *15* ticks y ocurre un *boost* de 100 ticks con hijos aún activos.

En el commit *365f2de* (*correr tests y registrar evidencias*) ejecutamos *mlfqtest 250* bajo ambas políticas guardando los registros completos con *tee* en el directorio *evidencias/*:
- Log completo de trazas en **MLFQ** (*TRACE=1*): [evidencias/evidencia_mlfq.log](evidencias/evidencia_mlfq.log)
- Log completo de trazas en **Round Robin** (*TRACE=1*): [evidencias/evidencia_rr.log](evidencias/evidencia_rr.log)

#### 1. Compilación de *MLFQ* con trazas activadas (*TRACE=1*)
![Compilación de MLFQ con TRACE=1](imagenes/11_compilacion_mlfq_trace_1.png)

#### 2. Ejecución de *mlfqtest 250* bajo *MLFQ* con trazas (*TRACE=1*)
![Ejecución de mlfqtest 250 en MLFQ con TRACE=1](imagenes/12_ejecucion_mlfqtest_250_mlfq_trace_1.png)

#### 3. Compilación de *RR* con trazas activadas (*TRACE=1*)
![Compilación de RR con TRACE=1](imagenes/13_compilacion_rr_trace_1.png)

#### 4. Ejecución de *mlfqtest 250* bajo *RR* con trazas (*TRACE=1*)
![Ejecución de mlfqtest 250 en RR con TRACE=1](imagenes/14_ejecucion_mlfqtest_250_rr_trace_1.png)

### 6.4. Resultado observado en las trazas y verificación de reglas

A partir del registro capturado en [evidencias/evidencia_mlfq.log (líneas 313–318)](evidencias/evidencia_mlfq.log#L313-L318) con *mlfqtest 250*, el proceso padre fue *pid=3* y los tres hijos fueron ***pid=4* (250 unidades)**, ***pid=5* (500 unidades)** y ***pid=6* (1000 unidades)**, todos creados en *tick=1300* dentro de *Q0* con consumo *0*.

Verificamos en las trazas las cinco situaciones exigidas por la guía:

#### 1. Alternancia entre hijos de igual prioridad
- **Lo esperado:** Dentro de una misma cola los hijos listos deben turnarse en orden de llegada (Round Robin) sin interrumpirse antes de agotar el quantum del nivel.
- **Lo observado ([evidencias/evidencia_mlfq.log, líneas 321–338](evidencias/evidencia_mlfq.log#L321-L338)):** En *Q0* (ticks *1302* a *1317*) se ejecutan en orden *pid=4* (5 ticks), *pid=5* (5 ticks) y *pid=6* (5 ticks). Luego, en *Q1* (ticks *1317* a *1347*), vuelven a alternarse exactamente en ese mismo orden de 10 en 10 ticks.
- **Conclusión:** **Se cumple la regla** de orden Round Robin dentro de cada cola.

#### 2. Descensos *Q0 → Q1* y *Q1 → Q2* para los tres hijos
- **Lo esperado:** Cada hijo debe bajar de *Q0* a *Q1* al acumular 5 ticks y de *Q1* a *Q2* al acumular 10 ticks, reiniciando su contador en cero en cada descenso.
- **Lo observado ([evidencias/evidencia_mlfq.log, líneas 321–338](evidencias/evidencia_mlfq.log#L321-L338)):** Los tres hijos (*pid=4*, *pid=5* y *pid=6*) descienden primero de *Q0* a *Q1* en los ticks *1307*, *1312* y *1317* tras registrar *used=5 reason=QUANTUM*, y luego descienden de *Q1* a *Q2* en los ticks *1327*, *1337* y *1347* tras registrar *used=10 reason=QUANTUM*, ingresando en cada nuevo nivel con *used=0*.
- **Conclusión:** **Se cumple la regla.** Los tres hijos descienden *Q0 → Q1 → Q2* respetando exactamente los presupuestos de 5 y 10 ticks.

#### 3. Rotación en *Q2* por agotamiento del quantum de 15 ticks
- **Lo esperado:** Al consumir 15 ticks en *Q2*, el proceso permanece en *Q2*, pasa al final de esa cola y reinicia su contador en cero.
- **Lo observado ([evidencias/evidencia_mlfq.log, líneas 347–352 y 371–379](evidencias/evidencia_mlfq.log#L347-L352)):** Tanto *pid=5* (en *tick=1371*) como *pid=6* (en *tick=1386*, y luego en *1432*, *1447* y *1462*) agotan sus 15 ticks registrando *event=ROTATE from=Q2 to=Q2 used=15 reason=QUANTUM* y rotan dentro de *Q2* reiniciando su contador a *0*.
- **Conclusión:** **Se cumple la regla** de rotación por agotamiento de quantum en *Q2*.

#### 4. Recuperación global de prioridad (*boost*) sobre hijos activos
- **Lo esperado:** Cada 100 ticks del sistema, los procesos listos y el proceso en ejecución suben a *Q0* con consumo cero (primero los listos y al final el que estaba ejecutándose), mientras los bloqueados no participan.
- **Lo observado ([evidencias/evidencia_mlfq.log, líneas 353–357 y 364–367](evidencias/evidencia_mlfq.log#L353-L357)):** En *tick=1400*, *pid=5* estaba ejecutándose en *Q2* (*used=14*) y *pid=6* esperaba listo en *Q2*. Al ejecutarse el *boost* (*event=BOOST from=Q2 to=Q0*), *pid=6* (que estaba listo) pasa primero a *Q0* y es despachado en *tick=1400*, mientras *pid=5* (que estaba corriendo) queda detrás en *Q0* con contador reiniciado. El padre *pid=3*, dormido en *wait(0)*, no participa en el *boost* y al despertar en *tick=1407* mantiene intacto su *used=2*.
- **Conclusión:** **Se cumple la regla** de recuperación global cada 100 ticks y preservación de procesos bloqueados.

#### 5. Terminación de los tres hijos y contraste con Round Robin
- **Lo esperado:** Los tres hijos deben finalizar correctamente aunque su último turno sea menor que el quantum, el padre debe recogerlos y bajo *RR* no deben aparecer descensos ni recuperaciones MLFQ.
- **Lo observado ([evidencias/evidencia_mlfq.log, líneas 340–342, 361–363 y 381–388](evidencias/evidencia_mlfq.log#L340-L388)):** *pid=4* termina en *tick=1356* (*Q2*, *used=9*, *tiempo_sistema=56*), *pid=5* en *tick=1407* (*Q0*, *used=2*, *tiempo_sistema=107*) y *pid=6* en *tick=1466* (*Q2*, *used=4*, *tiempo_sistema=166*), momento en que el padre *pid=3* despierta y termina también. En contraste, en [evidencias/evidencia_rr.log (líneas 330–765)](evidencias/evidencia_rr.log#L330-L765) todos los eventos registran *from=NA to=NA*, los tres hijos alternan de 1 en 1 tick (*used=1 reason=QUANTUM*) y no existe ningún evento *DEMOTE*, *ROTATE* ni *BOOST*.
- **Conclusión:** **Se cumplen todas las reglas** de terminación y fidelidad de la política *RR* original.

### 6.5. Medición del tiempo en el sistema sin trazas (*TRACE=0*, commit *365f2de*)

Para cada proceso medimos dentro del kernel usando exactamente los mismos puntos en *RR* y en *MLFQ*:

- ***t_creacion*:** se guarda al final de *kfork()* ([kernel/proc.c, línea 580](kernel/proc.c#L580)), justo cuando el hijo queda listo (*RUNNABLE*) antes de su primera ejecución.
- ***t_terminacion*:** se guarda apenas el hijo entra a *kexit()* ([kernel/proc.c, línea 625](kernel/proc.c#L625)), antes de cerrar archivos y antes de pasar a estado zombi (sin depender del instante en que el padre ejecute *wait*).
- ***tiempo_sistema = t_terminacion - t_creacion*:** mide el tiempo total en ticks del reloj que el hijo permaneció en el sistema (preparación en tubería, esperas en cola y uso de CPU).

Realizamos las corridas de comparación temporal con *TRACE=0* porque imprimir cientos de líneas de trazas por la consola serial emulada consume muchos ticks adicionales (afectando sobre todo a *RR*, que cambia de proceso cada 1 tick). Con *TRACE=0* se desactivan las trazas detalladas pero se conserva la línea final *metric* de cada proceso:
- Log completo de tiempos en **MLFQ** (*TRACE=0*): [evidencias/tiempos_mlfq.log (líneas 134–141)](evidencias/tiempos_mlfq.log#L134-L141)
- Log completo de tiempos en **Round Robin** (*TRACE=0*): [evidencias/tiempos_rr.log (líneas 134–141)](evidencias/tiempos_rr.log#L134-L141)

#### 5. Compilación de *MLFQ* sin trazas (*TRACE=0*)
![Compilación de MLFQ con TRACE=0](imagenes/15_compilacion_mlfq_trace_0.png)

#### 6. Ejecución de *mlfqtest 250* bajo *MLFQ* sin trazas (*TRACE=0*)
![Ejecución de mlfqtest 250 en MLFQ con TRACE=0](imagenes/16_ejecucion_mlfqtest_250_mlfq_trace_0.png)

#### 7. Compilación de *RR* sin trazas (*TRACE=0*)
![Compilación de RR con TRACE=0](imagenes/17_compilacion_rr_trace_0.png)

#### 8. Ejecución de *mlfqtest 250* bajo *RR* sin trazas (*TRACE=0*)
![Ejecución de mlfqtest 250 en RR con TRACE=0](imagenes/18_ejecucion_mlfqtest_250_rr_trace_0.png)

---

## 7. Comparación y análisis: MLFQ frente a Round Robin

Emparejamos los procesos por su **trabajo asignado** (*250*, *500* y *1000* unidades de cálculo con *base = 250*) a partir de las ejecuciones limpias con *TRACE=0* registradas en [evidencias/tiempos_rr.log](evidencias/tiempos_rr.log) y [evidencias/tiempos_mlfq.log](evidencias/tiempos_mlfq.log).

### 7.1. Registro detallado de ticks de creación y terminación (*TRACE=0*)

| Trabajo | Unidades | RR: *pid* (*t_creacion* → *t_terminacion*) | MLFQ: *pid* (*t_creacion* → *t_terminacion*) |
| :---- | ----: | :---- | :---- |
| **Trabajo 1** (*base*) | 250 | *pid=4* (*663* → *729*) | *pid=4* (*188* → *246*) |
| **Trabajo 2** (*2 × base*) | 500 | *pid=5* (*663* → *769*) | *pid=5* (*188* → *284*) |
| **Trabajo 3** (*4 × base*) | 1000 | *pid=6* (*663* → *813*) | *pid=6* (*188* → *338*) |

### 7.2. Tabla comparativa de tiempos en el sistema

| Trabajo | Unidades de cálculo | Tiempo en el sistema RR (ticks) | Tiempo en el sistema MLFQ (ticks) | Diferencia MLFQ − RR (ticks) |
| :---- | ----: | ----: | ----: | ----: |
| 1 | 250 | 66 | 58 | -8 |
| 2 | 500 | 106 | 96 | -10 |
| 3 | 1000 | 150 | 150 | 0 |

### 7.3. Explicación clara de las diferencias observadas

1. **¿Por qué el Trabajo 3 tarda exactamente lo mismo (150 ticks) en ambos planificadores?**
   Porque tenemos **una sola CPU** y ninguno de los tres hijos deja tiempos muertos: entre los tres necesitan en total ~150 ticks de procesador para completar las 1750 unidades de cálculo (*250 + 500 + 1000*). Sin importar en qué orden se repartan las tajadas de tiempo, el último proceso en terminar siempre acaba cuando se completa el 100 % del trabajo acumulado, es decir, a los 150 ticks.

2. **¿Por qué los Trabajos 1 y 2 terminan antes en MLFQ (-8 ticks y -10 ticks)?**
   - En **Round Robin**, la CPU cambia de proceso **cada 1 solo tick** (*4 → 5 → 6 → 4 → 5 → 6...*). Eso obliga al Trabajo 1 a avanzar de a un tick esperando siempre a que los Trabajos 2 y 3 reciban la misma cantidad de microturnos hasta el último instante, además de realizar muchos más cambios de contexto.
   - En **MLFQ**, los turnos son **bloques continuos más largos** (5 ticks en *Q0*, 10 en *Q1* y 15 en *Q2*). El Trabajo 1 (que necesita unos ~22–24 ticks efectivos de CPU) consume 5 ticks en *Q0*, 10 ticks en *Q1* y, cuando recibe su primer turno en *Q2* (que le da hasta 15 ticks seguidos), **logra rematar todo el cálculo que le faltaba de una sola vez**, sin tener que alternarse con los Trabajos 2 y 3 durante esos últimos ticks. Gracias a eso sale del sistema 8 ticks antes (*58* frente a *66*).
   - Una vez que el Trabajo 1 sale del camino en el tick *246*, quedan compitiendo únicamente los Trabajos 2 y 3 (habiendo pasado ambos por la recuperación global del tick *200*, mientras que la del tick *300* ocurre después cuando ya solo queda activo el Trabajo 3). Al repartirse turnos largos de hasta 15 ticks continuos, el Trabajo 2 logra rematar su tramo final en el tick *284* sin tener que alternar de 1 en 1 tick con el Trabajo 3, terminando 10 ticks antes que en *RR* (*96* frente a *106*).

3. **Efecto del entorno y de la instrumentación:**
   Aunque medimos con *TRACE=0* para eliminar el cuello de botella de imprimir cientos de trazas (con *TRACE=1* el tiempo total subía a *166* ticks en MLFQ y a *203* ticks en RR por la lentitud de escribir tanto texto en consola), cada hijo todavía imprime una línea corta *metric* al finalizar y QEMU corre emulado sobre el sistema operativo anfitrión Ubuntu. Por ello, entre distintas ejecuciones pueden existir pequeñas variaciones normales de 1 o 2 ticks según la carga momentánea del computador anfitrión y el instante exacto del reloj en que coincide el múltiplo de 100 ticks del *boost*.

---

## 8. Limitaciones y problemas conocidos

- **Alcance experimental centrado en CPU:** La única prueba obligatoria (*mlfqtest*) lanza tres procesos puramente calculadores (*CPU-bound*). Por lo tanto, los resultados experimentales demuestran el manejo de colas, quantums, descensos, rotaciones y *boost* bajo competencia por CPU, pero no evalúan experimentalmente procesos interactivos con mucha entrada/salida (donde MLFQ suele destacar aún más al mantenerlos en *Q0*).
- **Reglas verificadas en trazas frente a reglas verificadas por código:**
  - *Verificadas directamente en las trazas de ejecución:* creación e ingreso en *Q0* con consumo 0, selección por prioridad, orden Round Robin por nivel, descensos *Q0 → Q1 → Q2*, rotaciones de 15 ticks en *Q2*, recuperación global en múltiplo de 100 ticks (*tick=1400*) y conservación del estado de procesos bloqueados durante el sueño y el *boost* (observada en el proceso padre *pid=3*, que duerme en *wait* con *used=2* en *Q0* y despierta conservando exactamente *used=2*).
  - *Verificadas mediante diseño e inspección del código:* la cesión voluntaria con *yield()*, la llamada *exec()* sin reiniciar prioridad ni contador, el desalojo ubicando al proceso desplazado al **frente** de su cola (*queue_push_front*) cuando despierta alguien más prioritario a mitad de turno, y el caso puntual en que el agotamiento del quantum coincide en el mismo tick exacto con el *boost* de 100 ticks (priorizando el *boost* sin descenso en *mlfq_timer_tick*).
- **Configuración monoprocesador:** Tal como define el alcance del proyecto, las estructuras y mediciones están diseñadas y validadas para ejecutarse con una única CPU virtual (*CPUS=1*). No quedaron errores de compilación ni fallos pendientes.

---

## 9. Referencias y herramientas utilizadas

- **Repositorio oficial de XV6 para RISC-V (MIT PDOS):** https://github.com/mit-pdos/xv6-riscv — Código base del sistema operativo sobre el commit *fa2ddcb*.
- **Libro de XV6 (*xv6: a simple, Unix-like teaching operating system*), capítulo de planificación (*Scheduling*):** https://mit-pdos.github.io/xv6-riscv-book/sched.html — Referencia para comprender el funcionamiento de *scheduler()*, *sched()*, *swtch()*, el manejo de *p->lock* y las interrupciones de reloj en *trap.c*.
- **Operating Systems: Three Easy Pieces (*OSTEP*), capítulo sobre *MLFQ* (*Scheduling: The Multi-Level Feedback Queue*):** https://research.cs.wisc.edu/wind/OSTEP/cpu-sched-mlfq.pdf — Referencia conceptual sobre las colas multinivel con retroalimentación, reglas de descenso por presupuesto de CPU y recuperación periódica contra la inanición (*priority boost*).
- **Código de prueba base (*user/mlfqtest.c*):** Tomado del enunciado oficial del proyecto e integrado en la imagen de usuario de XV6.
- **Asistente de IA (modelo *Gemini* en *Antigravity*):** Utilizado como herramienta de apoyo para comprender errores de entorno, compilación y consola en QEMU, así como guía de aprendizaje de forma socrática para afianzar el funcionamiento interno del planificador de XV6 y verificar la coherencia de la entrega.

---

## 10. Video de sustentación

- **Enlace al video de sustentación:** https://drive.google.com/drive/folders/19AYL6MkX9NQHdcHpS6Pf1ck8xl-XHi3O?usp=sharing
