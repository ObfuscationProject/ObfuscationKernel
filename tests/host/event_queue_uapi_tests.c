#include "ok/uapi/event_queue.h"

#include <stddef.h>
#include <stdio.h>

#define AT(type, field, offset) _Static_assert(offsetof(struct type, field) == (offset), #type "." #field)

_Static_assert(sizeof(struct eq_prefix) == 8, "eq_prefix");
_Static_assert(sizeof(struct eq_setup) == 16, "eq_setup");
_Static_assert(sizeof(struct eq_value) == 16, "eq_value");
_Static_assert(sizeof(struct eq_info) == 40, "eq_info");
_Static_assert(sizeof(struct eq_batch) == 40, "eq_batch");
_Static_assert(sizeof(struct eq_op) == 64, "eq_op");
_Static_assert(sizeof(struct eq_result) == 32, "eq_result");
AT(eq_setup, depth, 8);
AT(eq_info, ops, 8);
AT(eq_info, features, 16);
AT(eq_info, depth, 24);
AT(eq_info, batch_max, 28);
AT(eq_info, byte_max, 32);
AT(eq_batch, version, 4);
AT(eq_batch, flags, 6);
AT(eq_batch, n, 8);
AT(eq_batch, cap, 12);
AT(eq_batch, sq, 16);
AT(eq_batch, cq, 24);
AT(eq_batch, until, 32);
AT(eq_op, user_data, 8);
AT(eq_op, deadline, 16);
AT(eq_op, addr, 24);
AT(eq_op, offset, 32);
AT(eq_op, arg, 40);
AT(eq_op, len, 48);
AT(eq_op, aux, 52);
AT(eq_op, fd, 56);
AT(eq_op, op, 60);
AT(eq_op, flags, 62);
AT(eq_result, user_data, 8);
AT(eq_result, result, 16);
AT(eq_result, flags, 24);
AT(eq_result, extra, 28);
_Static_assert(EQ_WITHDRAW == 13 && EQ_ENTER == 3 && EQ_JOB == 16 && EQ_END == 0x100000, "numbers");

int main(void)
{
    puts("PASS event queue C layout scope=model");
    return 0;
}
