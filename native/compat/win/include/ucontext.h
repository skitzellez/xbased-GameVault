/* xbased on Windows: a fault's context is the exception's CONTEXT, passed
 * as the void *ucontext the core's handlers take. */
#ifndef NC_WIN_UCONTEXT_H
#define NC_WIN_UCONTEXT_H
typedef void ucontext_t;
#endif
