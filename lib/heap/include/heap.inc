/**
 * API:
 * - HEAP_VALUE_TYPE: Data type stored in the heap
 * - HEAP_SIZE: Maximum size of the heap
 * - HEAP_COMPARE: Compares two heap members, strongly ordering them.
 * - HEAP_PREFIX: Prefix to add to all names
 */

// One layer of indirection so macro arguments get expanded first.
#define HEAP_CONCAT(a, b) HEAP_CONCAT_IMPL(a, b)
#define HEAP_CONCAT_IMPL(a, b) a##b

enum
{
    HEAP_CONCAT(HEAP_PREFIX, _maxsize) = HEAP_SIZE,
    HEAP_CONCAT(HEAP_PREFIX, _fail) = ~(unsigned)0,
};

struct HEAP_CONCAT(HEAP_PREFIX, _type)
{
    unsigned size;
    HEAP_VALUE_TYPE data[HEAP_CONCAT(HEAP_PREFIX, _maxsize)];
};

static struct HEAP_CONCAT(HEAP_PREFIX, _type) HEAP_CONCAT(HEAP_PREFIX, _state);

void HEAP_CONCAT(HEAP_PREFIX, _init)()
{
    HEAP_CONCAT(HEAP_PREFIX, _state).size = 0;
}

static inline void HEAP_CONCAT(HEAP_PREFIX, _swap)(HEAP_VALUE_TYPE *lhs,
                                                   HEAP_VALUE_TYPE *rhs)
{
    const HEAP_VALUE_TYPE tmp = *lhs;
    *lhs = *rhs;
    *rhs = tmp;
}

static unsigned HEAP_CONCAT(HEAP_PREFIX, _swim)(unsigned idx)
{
    if (idx == 0)
        return 0;
    struct HEAP_CONCAT(HEAP_PREFIX, _type) *v =
        &HEAP_CONCAT(HEAP_PREFIX, _state);
    for (unsigned parent = (idx - 1) / 2;
         idx > 0 && HEAP_COMPARE(v->data[idx], v->data[parent]);
         idx = parent, parent = (idx - 1) / 2)
    {
        HEAP_CONCAT(HEAP_PREFIX, _swap)(&v->data[idx], &v->data[parent]);
    }
    return idx;
}

static unsigned HEAP_CONCAT(HEAP_PREFIX, _sink)(unsigned idx)
{
    struct HEAP_CONCAT(HEAP_PREFIX, _type) *v =
        &HEAP_CONCAT(HEAP_PREFIX, _state);
    if (v->size < 2)
        return idx;
    unsigned last_parent_idx = (v->size - 2) / 2;

    while (idx <= last_parent_idx)
    {
        const unsigned left_child = idx * 2 + 1;
        const unsigned right_child = idx * 2 + 2;
        /* Sift down towards the higher-priority child. The right child
         * may be outside the heap; the left child always exists here
         * (idx <= last_parent_idx). Comparing the right child against
         * the sifted element first and swapping with it whenever it
         * compares higher -- without comparing the two children against
         * each other -- can swap with the right child even though the
         * left child has higher priority, which leaves the heap property
         * violated (the left child stays below a lower-priority parent).
         * Among equal elements no swap happens, keeping the operation
         * "semi-stable". */
        unsigned child = left_child;
        if (right_child < v->size &&
            HEAP_COMPARE(v->data[right_child], v->data[left_child]))
            child = right_child;
        if (HEAP_COMPARE(v->data[child], v->data[idx]))
        {
            HEAP_CONCAT(HEAP_PREFIX, _swap)(&v->data[child], &v->data[idx]);
            idx = child;
        }
        else
            break;
    }

    return idx;
}

unsigned HEAP_CONCAT(HEAP_PREFIX, _insert)(HEAP_VALUE_TYPE value)
{
    struct HEAP_CONCAT(HEAP_PREFIX, _type) *v =
        &HEAP_CONCAT(HEAP_PREFIX, _state);
    if (v->size == HEAP_SIZE)
        return HEAP_CONCAT(HEAP_PREFIX, _fail);
    unsigned idx = v->size++;
    v->data[idx] = value;
    return HEAP_CONCAT(HEAP_PREFIX, _swim)(idx);
}

void HEAP_CONCAT(HEAP_PREFIX, _delete)(unsigned idx)
{
    struct HEAP_CONCAT(HEAP_PREFIX, _type) *v =
        &HEAP_CONCAT(HEAP_PREFIX, _state);
    v->data[idx] = v->data[--v->size];
    HEAP_CONCAT(HEAP_PREFIX, _sink)(idx);
}

void HEAP_CONCAT(HEAP_PREFIX, _pop)()
{
    struct HEAP_CONCAT(HEAP_PREFIX, _type) *v =
        &HEAP_CONCAT(HEAP_PREFIX, _state);
    v->data[0] = v->data[--v->size];
    HEAP_CONCAT(HEAP_PREFIX, _sink)(0);
}
