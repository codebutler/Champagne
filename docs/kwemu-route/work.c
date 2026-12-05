/* Guest workload: integer code with memory operands, calls and returns.
 * Entry: work(mem, bytes) at offset 0 of the text section; no globals. */
typedef unsigned long u64; typedef unsigned int u32; typedef unsigned char u8;
#define NI __attribute__((noinline))
struct node { struct node *next; u64 key; u64 val; };
struct slot { u64 key; u64 val; };
static NI u64 rnd(u64 *s) { *s = *s * 6364136223846793005UL + 1442695040888963407UL; return *s >> 17; }
static NI u64 len(const u8 *p) { const u8 *q = p; while (*q) q++; return q - p; }
static NI void copy(u8 *d, const u8 *s, u64 n) { while (n--) *d++ = *s++; }
static NI u64 hash(const u8 *p, u64 n) { u64 h = 1469598103934665603UL; while (n--) h = (h ^ *p++) * 1099511628211UL; return h; }
static NI struct slot *find(struct slot *t, u64 mask, u64 key) {
    u64 i = (key * 0x9e3779b97f4a7c15UL) >> 40;
    for (;;) { struct slot *s = &t[i & mask]; if (s->key == key || s->key == 0) return s; i++; }
}
static NI void put(struct slot *t, u64 mask, u64 key, u64 val) { struct slot *s = find(t, mask, key); s->key = key; s->val += val; }
static NI u64 walk(struct node *n) { u64 a = 0; for (; n; n = n->next) a += n->key ^ (n->val >> 3); return a; }
static NI void sort(u32 *a, long lo, long hi) {
    while (lo < hi) {
        u32 p = a[(lo + hi) >> 1]; long i = lo, j = hi;
        while (i <= j) { while (a[i] < p) i++; while (a[j] > p) j--; if (i <= j) { u32 t = a[i]; a[i] = a[j]; a[j] = t; i++; j--; } }
        if (j - lo < hi - i) { sort(a, lo, j); lo = i; } else { sort(a, i, hi); hi = j; }
    }
}
__attribute__((section("__TEXT,__text"), used)) u64 work(u8 *mem, u64 rounds);
u64 work(u8 *mem, u64 rounds) {
    u64 seed = 88172645463325252UL, sum = 0;
    struct slot *tab = (struct slot *)mem;            /* 4096 slots, 64 KiB */
    struct node *nodes = (struct node *)(mem + 0x10000); /* 2048 nodes, 48 KiB */
    u32 *arr = (u32 *)(mem + 0x20000);                /* 8192 u32, 32 KiB */
    u8 *str = mem + 0x28000, *dst = mem + 0x29000;    /* strings */
    for (u64 r = 0; r < rounds; r++) {
        for (u64 i = 0; i < 4096 * sizeof(struct slot); i++) mem[i] = 0;
        for (u64 i = 0; i < 2000; i++) put(tab, 4095, 1 + (rnd(&seed) & 2047), i);
        struct node *head = 0;
        for (u64 i = 0; i < 2048; i++) { struct node *n = &nodes[(i * 613) & 2047]; n->key = rnd(&seed); n->val = find(tab, 4095, 1 + (n->key & 2047))->val; n->next = head; head = n; }
        sum += walk(head);
        for (u64 i = 0; i < 8192; i++) arr[i] = (u32)rnd(&seed);
        sort(arr, 0, 8191);
        sum += arr[r & 8191] + arr[4096];
        for (u64 i = 0; i < 40; i++) {
            u64 n = 16 + (rnd(&seed) & 63);
            for (u64 k = 0; k < n; k++) str[k] = 'a' + ((k * 7 + i + r) % 26);
            str[n] = 0;
            u64 l = len(str); copy(dst, str, l + 1); sum ^= hash(dst, l) + l;
        }
    }
    return sum;
}
