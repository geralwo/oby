#ifndef OBY_TERMINAL_H
#define OBY_TERMINAL_H

/* Terminal modes belong to the process device, not a VM/thread. Mode changes
   and restoration are serialized. The application coordinates session lifetime
   and multi-call output/mode sequences; restoration also runs at process exit. */
void terminal_register_natives(void);

#endif // OBY_TERMINAL_H
