// REQUIRES: bpf-registered-target
// RUN: %clang -target bpf -Xclang -target-feature -Xclang +typed-arena -emit-llvm -S -g -Xclang -disable-llvm-passes %s -o - | FileCheck %s
// RUN: %clang -target bpf -Xclang -target-feature -Xclang +typed-arena -emit-llvm -S -g -O2 %s -o - | FileCheck %s --check-prefix=OPT
// RUN: %clang -target bpf -Xclang -target-feature -Xclang +typed-arena -S -g -O2 %s -o - | FileCheck %s --check-prefix=ASM
// RUN: %clang -target bpf -emit-llvm -S -g -O2 %s -o - | FileCheck %s --check-prefix=OFF
// RUN: %clang -target bpf -Xclang -target-feature -Xclang +typed-arena -emit-llvm -S -O2 -DNO_BUILTIN %s -o - | FileCheck %s --check-prefix=NODBG

// With the typed-arena feature, an __arena pointer to a typed record is cast
// where it is used as an address, not where it is converted or compared. A
// pointer in the default address space is never cast. Without the feature,
// or without debug information to name the record with, nothing is inserted.

#define __arena __attribute__((address_space(1))) __attribute__((btf_type_tag("arena")))
#define __kptr __attribute__((btf_type_tag("kptr")))
#define NULL ((void *)0)

struct task_struct;
struct bpf_timer {
  unsigned long long __opaque[2];
};

struct node {
  struct task_struct __kptr *task;
  struct node __arena *next;
  struct bpf_timer timer;
  long value;
};

/* A pointer to a typed record does not make a struct typed. */
struct head {
  struct node __arena *first;
  long count;
};

/* Typed through the typed records it embeds. */
struct wrap {
  long tag;
  struct node n;
  struct node arr[2];
};

/* The kernel finds no special fields in a union. */
union either {
  struct node n;
  long raw;
};

/* Only pointers to itself and no special field: not typed. */
struct plain {
  struct plain __arena *next;
  long value;
};

extern void *bpf_obj_new(void);
extern long bpf_timer_init(struct bpf_timer *timer, void *map,
                           unsigned long flags);
extern void pass(struct node __arena *n);

// A walk casts the node before each access, after the test against NULL.
// The head only points to a typed record and is read as raw arena memory,
// through addr_space_cast. The node is read through the cast, in address
// space 0, with no addr_space_cast.
// CHECK-LABEL: define dso_local i64 @sum
// CHECK-NOT: call ptr @llvm.bpf.arena.type.cast
// CHECK: icmp ne ptr addrspace(1) %{{[0-9]+}}, null
// CHECK: %[[V:[0-9]+]] = ptrtoint ptr addrspace(1) %{{[0-9]+}} to i64
// CHECK-NEXT: %[[N:[0-9]+]] = call ptr @llvm.bpf.arena.type.cast(i64 %[[V]], ptr null), !dbg !{{[0-9]+}}, !llvm.preserve.access.index ![[NODE:[0-9]+]]
// CHECK-NEXT: getelementptr inbounds nuw %struct.node, ptr %[[N]], i32 0, i32 3
// CHECK: ret i64
//
// Optimized, the node is one value per iteration and is cast once.
// OPT-LABEL: define dso_local i64 @sum
// OPT-COUNT-1: call ptr @llvm.bpf.arena.type.cast(i64 %{{[a-z0-9.]+}}, ptr nonnull @"llvm.btf_type_id.{{[0-9]+}}$6")
// OPT-NOT: call ptr @llvm.bpf.arena.type.cast
//
// ASM-LABEL: sum:
// ASM: addr_space_cast(r1, 0, 1)
// ASM-NOT: addr_space_cast
// ASM: arena_type_cast
// ASM-NOT: addr_space_cast
// ASM: exit
long sum(struct head __arena *h)
{
  long s = 0;
  for (struct node __arena *n = h->first; n; n = n->next)
    s += n->value;
  return s;
}

// Pointers stored into a typed object are stored as they are, the list
// terminator included: a cast would turn NULL into the first object.
// OPT-LABEL: define dso_local void @link
// OPT: call ptr @llvm.bpf.arena.type.cast
// OPT-NEXT: getelementptr
// OPT-NEXT: store ptr addrspace(1) %b, ptr
// OPT: call ptr @llvm.bpf.arena.type.cast
// OPT-NEXT: getelementptr
// OPT-NEXT: store ptr addrspace(1) null, ptr
// OPT-NOT: call ptr @llvm.bpf.arena.type.cast
// OPT: ret void
void link(struct node __arena *a, struct node __arena *b)
{
  a->next = b;
  b->next = NULL;
}

// A pointer loaded from an object, tested and passed on, is not cast.
// OPT-LABEL: define dso_local void @next
// OPT-COUNT-1: call ptr @llvm.bpf.arena.type.cast
// OPT-NOT: call ptr @llvm.bpf.arena.type.cast
// OPT: icmp eq ptr addrspace(1) %[[Q:[0-9a-z.]+]], null
// OPT: call void @pass(ptr addrspace(1) noundef nonnull %[[Q]])
void next(struct node __arena *n)
{
  struct node __arena *q = n->next;

  if (q)
    pass(q);
}

// The kptr field is exchanged at the cast object.
// OPT-LABEL: define dso_local ptr @xchg
// OPT: %[[C:[0-9]+]] = {{.*}}call ptr @llvm.bpf.arena.type.cast
// OPT-NEXT: ptrtoint ptr %t to i64
// OPT-NEXT: atomicrmw xchg ptr %[[C]], i64
struct task_struct *xchg(struct node __arena *n, struct task_struct *t)
{
  return __sync_lock_test_and_set(&n->task, t);
}

// The address of a member converted to the default address space is the cast
// object plus the offset of the member, with no addr_space_cast in between.
// CHECK-LABEL: define dso_local i64 @timer
// CHECK-NOT: addrspacecast
// CHECK: %[[T:[0-9]+]] = call ptr @llvm.bpf.arena.type.cast
// CHECK-NOT: addrspacecast
// CHECK: %[[F:[a-z0-9]+]] = getelementptr inbounds nuw %struct.node, ptr %[[T]], i32 0, i32 2
// CHECK-NOT: addrspacecast
// CHECK: call i64 @bpf_timer_init(ptr noundef %[[F]]
long timer(struct node __arena *n, void *map)
{
  return bpf_timer_init((struct bpf_timer *)&n->timer, map, 0);
}

// Kept as an __arena pointer, the address of a member is converted into
// address space 1, like any pointer in address space 0.
// CHECK-LABEL: define dso_local void @member_as1
// CHECK: call ptr @llvm.bpf.arena.type.cast
// CHECK: addrspacecast ptr %{{[a-z0-9]+}} to ptr addrspace(1)
void member_as1(struct node __arena *n)
{
  long __arena *v = &n->value;

  *v = 1;
}

// A typed record embedded in another one, or in an array member, is reached
// through one cast of the outer object, also when its address is taken.
// CHECK-LABEL: define dso_local i64 @embedded
// CHECK-NOT: !llvm.preserve.access.index ![[NODE]]
// CHECK: ret i64
// OPT-LABEL: define dso_local i64 @embedded
// OPT-COUNT-1: call ptr @llvm.bpf.arena.type.cast
// OPT-NOT: call ptr @llvm.bpf.arena.type.cast
// OPT: ret i64
long embedded(struct wrap __arena *w, union either __arena *u)
{
  return w->n.value + w->arr[1].value + (&w->n)->value + u->raw;
}

// Comparing and copying __arena pointers emits no cast.
// OPT-LABEL: define {{.*}} i32 @same(
// OPT-NOT: call ptr @llvm.bpf.arena.type.cast
// OPT: ret i32
int same(struct node __arena *a, struct node __arena *b)
{
  struct node __arena *c = a;

  return c == b;
}

// The explicit builtin's result, in the default address space, is not cast
// again. The builtin needs debug information, so the run without it leaves
// it out.
#ifndef NO_BUILTIN
// OPT-LABEL: define dso_local i64 @explicit
// OPT-COUNT-1: call ptr @llvm.bpf.arena.type.cast
// OPT-NOT: call ptr @llvm.bpf.arena.type.cast
long explicit(unsigned long v)
{
  return ((struct node *)__builtin_bpf_arena_type_cast(v, *(struct node *)0))->value;
}
#endif

// A struct with nothing but pointers to itself is not typed.
// OPT-LABEL: define dso_local i64 @plain_sum
// OPT-NOT: call ptr @llvm.bpf.arena.type.cast
// OPT: ret i64
long plain_sum(struct plain __arena *p)
{
  long s = 0;

  for (; p; p = p->next)
    s += p->value;
  return s;
}

// Typed records in the default address space are never cast: a map value,
// a bpf_obj_new() object, an object on the stack, a callback argument.
// OPT-LABEL: define dso_local i64 @map_value
// OPT-NOT: call ptr @llvm.bpf.arena.type.cast
// OPT: ret i64
long map_value(struct node *v)
{
  return v->value + v->timer.__opaque[0];
}

// OPT-LABEL: define dso_local i64 @obj_new
// OPT-NOT: call ptr @llvm.bpf.arena.type.cast
// OPT: ret i64
long obj_new(void)
{
  struct node *n = bpf_obj_new();

  if (!n)
    return 0;
  n->value = 1;
  return (long)n;
}

// OPT-LABEL: define dso_local i64 @stack
// OPT-NOT: call ptr @llvm.bpf.arena.type.cast
// OPT: ret i64
long stack(long x)
{
  struct node s = {};
  struct node *p = &s;

  p->value = x;
  return bpf_timer_init(&p->timer, NULL, 0) + p->value;
}

// OPT-LABEL: define {{.*}} i64 @callback(
// OPT-NOT: call ptr @llvm.bpf.arena.type.cast
// OPT: ret i64
long callback(void *map, int *key, struct node *val, void *ctx)
{
  val->value++;
  return 0;
}

// CHECK: ![[NODE]] = distinct !DICompositeType(tag: DW_TAG_structure_type, name: "node"

// Without the feature, or without debug information, the explicit builtin is
// the only source of casts, and accesses through __arena pointers are raw
// arena accesses.
// OFF-LABEL: define dso_local i64 @sum
// OFF-NOT: call ptr @llvm.bpf.arena.type.cast
// OFF: load i64, ptr addrspace(1)
// OFF-LABEL: define dso_local i64 @explicit
// OFF: call ptr @llvm.bpf.arena.type.cast
// OFF-LABEL: define dso_local i64 @map_value
// OFF-NOT: call ptr @llvm.bpf.arena.type.cast
// NODBG-LABEL: define dso_local i64 @sum
// NODBG-NOT: call ptr @llvm.bpf.arena.type.cast
// NODBG-LABEL: define dso_local void @link
// NODBG-NOT: call ptr @llvm.bpf.arena.type.cast
// NODBG: ret void
