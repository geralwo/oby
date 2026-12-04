#include "included.h"
struct Position { double x; double y; };
enum Mode { MODE_NONE=0, MODE_READ=1, MODE_WRITE=2 };
typedef struct ResourceImpl *Resource;
long compute(int count, const char *label);
