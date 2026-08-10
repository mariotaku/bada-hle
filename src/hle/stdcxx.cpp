#include "cpu.h"
#include "dispatch.h"
#include "guest.h"
#include <cstdio>
#include <string>

// Guest libstdc++ (GLIBCXX_3.4, pre-C++11) primitives, implemented on guest
// memory. The guest's layouts differ from the host's modern libstdc++ (COW
// string vs SSO, 8-byte std::list), so these can't be forwarded -- they're
// pure algorithms over guest node/rep structures. These are high-fan-in: a
// stubbed _Rb_tree_increment made std::map iteration loop forever.

namespace {

// ===================== std::_Rb_tree_node_base =====================
// { _M_color@0 (0=red,1=black), _M_parent@4, _M_left@8, _M_right@12 }
uint32_t L(Cpu& c, uint32_t n) { return c.read_u32(n + 8); }
uint32_t R(Cpu& c, uint32_t n) { return c.read_u32(n + 12); }
uint32_t P(Cpu& c, uint32_t n) { return c.read_u32(n + 4); }
uint32_t COL(Cpu& c, uint32_t n) { return c.read_u32(n); }
void setL(Cpu& c, uint32_t n, uint32_t v) { c.write_u32(n + 8, v); }
void setR(Cpu& c, uint32_t n, uint32_t v) { c.write_u32(n + 12, v); }
void setP(Cpu& c, uint32_t n, uint32_t v) { c.write_u32(n + 4, v); }
void setC(Cpu& c, uint32_t n, uint32_t v) { c.write_u32(n, v); }
constexpr uint32_t RED = 0, BLACK = 1;

uint32_t tree_increment(Cpu& c, uint32_t x) {
    if (R(c, x)) {
        x = R(c, x);
        while (L(c, x)) {
            x = L(c, x);
        }
    } else {
        uint32_t y = P(c, x);
        while (x == R(c, y)) {
            x = y;
            y = P(c, y);
        }
        if (R(c, x) != y) {
            x = y;
        }
    }
    return x;
}
uint32_t tree_decrement(Cpu& c, uint32_t x) {
    if (COL(c, x) == RED && P(c, P(c, x)) == x) {
        return R(c, x); // header
    }
    if (L(c, x)) {
        uint32_t y = L(c, x);
        while (R(c, y)) {
            y = R(c, y);
        }
        return y;
    }
    uint32_t y = P(c, x);
    while (x == L(c, y)) {
        x = y;
        y = P(c, y);
    }
    return y;
}
void s_inc(Cpu& c) { c.set_ret32(tree_increment(c, c.arg32(0))); }
void s_dec(Cpu& c) { c.set_ret32(tree_decrement(c, c.arg32(0))); }

void rotate_left(Cpu& c, uint32_t x, uint32_t& root) {
    uint32_t y = R(c, x);
    setR(c, x, L(c, y));
    if (L(c, y)) {
        setP(c, L(c, y), x);
    }
    setP(c, y, P(c, x));
    if (x == root) {
        root = y;
    } else if (x == L(c, P(c, x))) {
        setL(c, P(c, x), y);
    } else {
        setR(c, P(c, x), y);
    }
    setL(c, y, x);
    setP(c, x, y);
}
void rotate_right(Cpu& c, uint32_t x, uint32_t& root) {
    uint32_t y = L(c, x);
    setL(c, x, R(c, y));
    if (R(c, y)) {
        setP(c, R(c, y), x);
    }
    setP(c, y, P(c, x));
    if (x == root) {
        root = y;
    } else if (x == R(c, P(c, x))) {
        setR(c, P(c, x), y);
    } else {
        setL(c, P(c, x), y);
    }
    setR(c, y, x);
    setP(c, x, y);
}
// _Rb_tree_insert_and_rebalance(bool insert_left, x, p, header&)
void s_insert(Cpu& c) {
    uint32_t insert_left = c.arg32(0), x = c.arg32(1), p = c.arg32(2), header = c.arg32(3);
    setC(c, x, RED);
    setP(c, x, p);
    setL(c, x, 0);
    setR(c, x, 0);
    if (insert_left) {
        setL(c, p, x);
        if (p == header) {
            setP(c, header, x);
            setR(c, header, x);
        } else if (p == L(c, header)) {
            setL(c, header, x);
        }
    } else {
        setR(c, p, x);
        if (p == R(c, header)) {
            setR(c, header, x);
        }
    }
    uint32_t root = P(c, header);
    while (x != root && COL(c, P(c, x)) == RED) {
        uint32_t xpp = P(c, P(c, x));
        if (P(c, x) == L(c, xpp)) {
            uint32_t y = R(c, xpp);
            if (y && COL(c, y) == RED) {
                setC(c, P(c, x), BLACK);
                setC(c, y, BLACK);
                setC(c, xpp, RED);
                x = xpp;
            } else {
                if (x == R(c, P(c, x))) {
                    x = P(c, x);
                    rotate_left(c, x, root);
                }
                setC(c, P(c, x), BLACK);
                setC(c, P(c, P(c, x)), RED);
                rotate_right(c, P(c, P(c, x)), root);
            }
        } else {
            uint32_t y = L(c, xpp);
            if (y && COL(c, y) == RED) {
                setC(c, P(c, x), BLACK);
                setC(c, y, BLACK);
                setC(c, xpp, RED);
                x = xpp;
            } else {
                if (x == L(c, P(c, x))) {
                    x = P(c, x);
                    rotate_right(c, x, root);
                }
                setC(c, P(c, x), BLACK);
                setC(c, P(c, P(c, x)), RED);
                rotate_left(c, P(c, P(c, x)), root);
            }
        }
    }
    setC(c, root, BLACK);
    setP(c, header, root);
}
uint32_t minimum(Cpu& c, uint32_t x) {
    while (L(c, x)) {
        x = L(c, x);
    }
    return x;
}
uint32_t maximum(Cpu& c, uint32_t x) {
    while (R(c, x)) {
        x = R(c, x);
    }
    return x;
}
uint32_t colsafe(Cpu& c, uint32_t n) { return n ? COL(c, n) : BLACK; }
// _Rb_tree_rebalance_for_erase(z, header&) -> returns z (the removed node)
void s_erase(Cpu& c) {
    uint32_t z = c.arg32(0), header = c.arg32(1);
    uint32_t root = P(c, header), leftmost = L(c, header), rightmost = R(c, header);
    uint32_t y = z, x = 0, xparent = 0;
    if (!L(c, y)) {
        x = R(c, y);
    } else if (!R(c, y)) {
        x = L(c, y);
    } else {
        y = R(c, y);
        while (L(c, y)) {
            y = L(c, y);
        }
        x = R(c, y);
    }
    if (y != z) {
        setP(c, L(c, z), y);
        setL(c, y, L(c, z));
        if (y != R(c, z)) {
            xparent = P(c, y);
            if (x) {
                setP(c, x, P(c, y));
            }
            setL(c, P(c, y), x);
            setR(c, y, R(c, z));
            setP(c, R(c, z), y);
        } else {
            xparent = y;
        }
        if (root == z) {
            root = y;
        } else if (L(c, P(c, z)) == z) {
            setL(c, P(c, z), y);
        } else {
            setR(c, P(c, z), y);
        }
        setP(c, y, P(c, z));
        uint32_t tc = COL(c, y);
        setC(c, y, COL(c, z));
        setC(c, z, tc);
        y = z; // y now points to the node to actually remove
    } else {
        xparent = P(c, y);
        if (x) {
            setP(c, x, P(c, y));
        }
        if (root == z) {
            root = x;
        } else if (L(c, P(c, z)) == z) {
            setL(c, P(c, z), x);
        } else {
            setR(c, P(c, z), x);
        }
        if (leftmost == z) {
            leftmost = R(c, z) ? (x ? minimum(c, x) : xparent) : xparent;
        }
        if (rightmost == z) {
            rightmost = L(c, z) ? (x ? maximum(c, x) : xparent) : xparent;
        }
    }
    if (COL(c, y) != RED) {
        while (x != root && colsafe(c, x) == BLACK) {
            if (x == L(c, xparent)) {
                uint32_t w = R(c, xparent);
                if (COL(c, w) == RED) {
                    setC(c, w, BLACK);
                    setC(c, xparent, RED);
                    rotate_left(c, xparent, root);
                    w = R(c, xparent);
                }
                if (colsafe(c, L(c, w)) == BLACK && colsafe(c, R(c, w)) == BLACK) {
                    setC(c, w, RED);
                    x = xparent;
                    xparent = P(c, xparent);
                } else {
                    if (colsafe(c, R(c, w)) == BLACK) {
                        if (L(c, w)) {
                            setC(c, L(c, w), BLACK);
                        }
                        setC(c, w, RED);
                        rotate_right(c, w, root);
                        w = R(c, xparent);
                    }
                    setC(c, w, COL(c, xparent));
                    setC(c, xparent, BLACK);
                    if (R(c, w)) {
                        setC(c, R(c, w), BLACK);
                    }
                    rotate_left(c, xparent, root);
                    x = root;
                }
            } else {
                uint32_t w = L(c, xparent);
                if (COL(c, w) == RED) {
                    setC(c, w, BLACK);
                    setC(c, xparent, RED);
                    rotate_right(c, xparent, root);
                    w = L(c, xparent);
                }
                if (colsafe(c, R(c, w)) == BLACK && colsafe(c, L(c, w)) == BLACK) {
                    setC(c, w, RED);
                    x = xparent;
                    xparent = P(c, xparent);
                } else {
                    if (colsafe(c, L(c, w)) == BLACK) {
                        if (R(c, w)) {
                            setC(c, R(c, w), BLACK);
                        }
                        setC(c, w, RED);
                        rotate_left(c, w, root);
                        w = L(c, xparent);
                    }
                    setC(c, w, COL(c, xparent));
                    setC(c, xparent, BLACK);
                    if (L(c, w)) {
                        setC(c, L(c, w), BLACK);
                    }
                    rotate_right(c, xparent, root);
                    x = root;
                }
            }
        }
        if (x) {
            setC(c, x, BLACK);
        }
    }
    setP(c, header, root);
    setL(c, header, leftmost);
    setR(c, header, rightmost);
    c.set_ret32(z);
}

// ===================== std::string (COW, GLIBCXX_3.4) =====================
// object = { char* _M_p }; _Rep at _M_p-12 = { len@0, cap@4, refcount@8 }; data@_M_p.
// Implemented EAGER (deep copy, no real sharing): every rep we build is marked
// leaked (refcount -1), so the guest's inlined _M_grab clones instead of
// sharing and no inlined path ever needs real COW. The guest inlines size(),
// c_str(), operator[] and the destructor, reading the _Rep directly, so the
// header must stay exact.
constexpr uint32_t kNpos = 0xffffffffu;
constexpr uint32_t kLeaked = 0xffffffffu; // refcount -1: unshared, mutable in place
constexpr uint32_t kMinCap = 15;

uint32_t str_len(Cpu& c, uint32_t p) { return p ? c.read_u32(p - 12) : 0; }
uint32_t str_cap(Cpu& c, uint32_t p) { return p ? c.read_u32(p - 8) : 0; }
// True for a rep on the guest heap, i.e. one we may write to. A string the
// guest default-constructed inline still points at the shared
// _Rep::_S_empty_rep_storage -- a 16-byte data-import stub that must stay empty.
bool str_owned(uint32_t p) {
    return p >= guest::HEAP_BASE + 12 && p < guest::HEAP_BASE + guest::HEAP_SIZE;
}
std::string str_get(Cpu& c, uint32_t p) {
    uint32_t n = str_len(c, p);
    std::string s(n, 0);
    if (n) {
        c.read_mem(p, &s[0], n);
    }
    return s;
}
// Fresh zero-length buffer with room for `cap` chars plus the NUL.
uint32_t str_alloc(Cpu& c, uint32_t cap) {
    uint32_t rep = c.alloc(12 + cap + 1, 4);
    c.write_u32(rep, 0);
    c.write_u32(rep + 4, cap);
    c.write_u32(rep + 8, kLeaked);
    uint8_t z = 0;
    c.write_mem(rep + 12, &z, 1);
    return rep + 12;
}
// Store s in a buffer the caller already sized. Keeps the NUL terminator.
void str_write(Cpu& c, uint32_t p, const std::string& s) {
    c.write_u32(p - 12, (uint32_t)s.size());
    if (!s.empty()) {
        c.write_mem(p, s.data(), s.size());
    }
    uint8_t z = 0;
    c.write_mem(p + s.size(), &z, 1);
}
// Double on growth: the guest heap is a bump allocator, so an append loop that
// reallocates per character eats it.
uint32_t grow_cap(uint32_t need, uint32_t old) {
    uint32_t cap = old < kMinCap ? kMinCap : old;
    while (cap < need) {
        cap *= 2;
    }
    return cap;
}
uint32_t str_make(Cpu& c, const std::string& s) {
    uint32_t p = str_alloc(c, grow_cap((uint32_t)s.size(), 0));
    str_write(c, p, s);
    return p;
}
uint32_t this_str(Cpu& c, uint32_t obj) { return c.read_u32(obj); } // _M_p
// Set *obj to s. Reuses the current buffer when we own it, nobody else shares
// it and it still fits; otherwise allocates and repoints _M_p.
uint32_t str_assign(Cpu& c, uint32_t obj, const std::string& s, bool force_new = false) {
    uint32_t p = this_str(c, obj);
    bool owned = str_owned(p);
    int32_t ref = owned ? (int32_t)c.read_u32(p - 4) : 0;
    if (force_new || !owned || ref > 0 || str_cap(c, p) < s.size()) {
        if (owned && ref > 0) {
            c.write_u32(p - 4, (uint32_t)(ref - 1)); // drop our share of the old rep
        }
        uint32_t np = str_alloc(c, grow_cap((uint32_t)s.size(), owned ? str_cap(c, p) : 0));
        c.write_u32(obj, np);
        p = np;
    } else {
        c.write_u32(p - 4, kLeaked);
    }
    str_write(c, p, s);
    return p;
}
std::string this_get(Cpu& c, uint32_t obj) { return str_get(c, this_str(c, obj)); }
// guest size_type <-> host size_t, mapping npos both ways.
size_t hpos(uint32_t v) { return v == kNpos ? std::string::npos : (size_t)v; }
uint32_t gpos(size_t v) { return v == std::string::npos ? kNpos : (uint32_t)v; }

void ss_default(Cpu& c) {
    uint32_t o = c.arg32(0);
    c.write_u32(o, str_make(c, ""));
    c.set_ret32(o);
}
void ss_cstr(Cpu& c) {
    uint32_t o = c.arg32(0);
    c.write_u32(o, str_make(c, c.read_cstr(c.arg32(1))));
    c.set_ret32(o);
}
void ss_copy(Cpu& c) {
    uint32_t o = c.arg32(0);
    c.write_u32(o, str_make(c, str_get(c, this_str(c, c.arg32(1)))));
    c.set_ret32(o);
}
void ss_copy_sub(Cpu& c) {
    uint32_t o = c.arg32(0);
    std::string s = str_get(c, this_str(c, c.arg32(1)));
    uint32_t pos = c.arg32(2), n = c.arg32(3);
    c.write_u32(o, str_make(c, pos <= s.size() ? s.substr(pos, n) : std::string()));
    c.set_ret32(o);
}
// string(n, ch, alloc)
void ss_fill_ctor(Cpu& c) {
    uint32_t o = c.arg32(0), n = c.arg32(1);
    c.write_u32(o, str_make(c, std::string(n, (char)c.arg32(2))));
    c.set_ret32(o);
}
// string(const char* s, n, alloc)
void ss_cstr_n_ctor(Cpu& c) {
    uint32_t o = c.arg32(0), p = c.arg32(1), n = c.arg32(2);
    std::string s(n, 0);
    if (n) {
        c.read_mem(p, &s[0], n);
    }
    c.write_u32(o, str_make(c, s));
    c.set_ret32(o);
}
void ss_dtor(Cpu& c) { c.set_ret32(0); }
void ss_assign_cstr_n(Cpu& c) {
    uint32_t o = c.arg32(0), p = c.arg32(1), n = c.arg32(2);
    std::string s(n, 0);
    if (n) {
        c.read_mem(p, &s[0], n);
    }
    str_assign(c, o, s);
    c.set_ret32(o);
}
void ss_assign_copy(Cpu& c) {
    uint32_t o = c.arg32(0);
    str_assign(c, o, this_get(c, c.arg32(1)));
    c.set_ret32(o);
}
void ss_assign_cstr(Cpu& c) {
    uint32_t o = c.arg32(0);
    str_assign(c, o, c.read_cstr(c.arg32(1)));
    c.set_ret32(o);
}
void ss_assign_char(Cpu& c) { // operator=(char)
    uint32_t o = c.arg32(0);
    str_assign(c, o, std::string(1, (char)c.arg32(1)));
    c.set_ret32(o);
}
void ss_size(Cpu& c) { c.set_ret32(str_len(c, this_str(c, c.arg32(0)))); }
void ss_index(Cpu& c) { c.set_ret32(this_str(c, c.arg32(0)) + c.arg32(1)); } // char&
void ss_compare_cstr(Cpu& c) { c.set_ret32((uint32_t)str_get(c, this_str(c, c.arg32(0))).compare(c.read_cstr(c.arg32(1)))); }
void ss_compare(Cpu& c) { c.set_ret32((uint32_t)str_get(c, this_str(c, c.arg32(0))).compare(str_get(c, this_str(c, c.arg32(1))))); }
void ss_append_cstr(Cpu& c) {
    uint32_t o = c.arg32(0);
    str_assign(c, o, this_get(c, o) + c.read_cstr(c.arg32(1)));
    c.set_ret32(o);
}
void ss_append_copy(Cpu& c) { // append(const string&)
    uint32_t o = c.arg32(0);
    str_assign(c, o, this_get(c, o) + this_get(c, c.arg32(1)));
    c.set_ret32(o);
}
void ss_append_cstr_n(Cpu& c) { // append(const char* s, n)
    uint32_t o = c.arg32(0), p = c.arg32(1), n = c.arg32(2);
    std::string s(n, 0);
    if (n) {
        c.read_mem(p, &s[0], n);
    }
    str_assign(c, o, this_get(c, o) + s);
    c.set_ret32(o);
}
void ss_append_fill(Cpu& c) { // append(n, ch)
    uint32_t o = c.arg32(0), n = c.arg32(1);
    str_assign(c, o, this_get(c, o) + std::string(n, (char)c.arg32(2)));
    c.set_ret32(o);
}
void ss_push_back(Cpu& c) {
    uint32_t o = c.arg32(0);
    str_assign(c, o, this_get(c, o) + (char)c.arg32(1));
    c.set_ret32(o);
}
// _M_leak()/_M_leak_hard(): give the object a private, mutable rep. Inlined mutators call
// this before writing through data(), so it must repoint _M_p off the shared
// empty rep -- stubbing it is what let the guest write into that stub.
void ss_leak_hard(Cpu& c) {
    uint32_t o = c.arg32(0), p = this_str(c, o);
    int32_t ref = str_owned(p) ? (int32_t)c.read_u32(p - 4) : 0;
    if (!str_owned(p) || ref > 0) {
        str_assign(c, o, str_get(c, p), /*force_new=*/true);
    } else {
        c.write_u32(p - 4, kLeaked);
    }
    c.set_ret32(0);
}
// _Rep::_M_destroy(alloc): the guest heap is a bump allocator, nothing to free.
void rep_destroy(Cpu& c) { c.set_ret32(0); }
// reserve(n): capacity >= max(n, size()), contents kept.
void ss_reserve(Cpu& c) {
    uint32_t o = c.arg32(0), n = c.arg32(1), p = this_str(c, o);
    std::string s = str_get(c, p);
    if (n < s.size()) {
        n = (uint32_t)s.size();
    }
    if (!str_owned(p) || (int32_t)c.read_u32(p - 4) > 0 || str_cap(c, p) < n) {
        uint32_t np = str_alloc(c, n);
        str_write(c, np, s);
        c.write_u32(o, np);
    }
    c.set_ret32(0);
}
// _M_mutate(pos, len1, len2): drop len1 chars at pos and open a len2-char hole
// there, moving the tail. The caller fills the hole itself.
void ss_mutate(Cpu& c) {
    uint32_t o = c.arg32(0), pos = c.arg32(1), len1 = c.arg32(2), len2 = c.arg32(3);
    std::string s = this_get(c, o);
    if (pos > s.size()) {
        pos = (uint32_t)s.size();
    }
    if (len1 > s.size() - pos) {
        len1 = (uint32_t)s.size() - pos;
    }
    str_assign(c, o, s.substr(0, pos) + std::string(len2, '\0') + s.substr(pos + len1));
    c.set_ret32(0);
}
// _M_replace_aux(pos, n1, n2, ch)
void ss_replace_aux(Cpu& c) {
    uint32_t o = c.arg32(0), pos = c.arg32(1), n1 = c.arg32(2), n2 = c.arg32(3);
    std::string s = this_get(c, o);
    if (pos <= s.size()) {
        s.replace(pos, n1, std::string(n2, (char)c.arg32(4)));
        str_assign(c, o, s);
    }
    c.set_ret32(o);
}
// replace(pos, n1, const char* s, n2)
void ss_replace_cstr_n(Cpu& c) {
    uint32_t o = c.arg32(0), pos = c.arg32(1), n1 = c.arg32(2), p = c.arg32(3), n2 = c.arg32(4);
    std::string rep(n2, 0);
    if (n2) {
        c.read_mem(p, &rep[0], n2);
    }
    std::string s = this_get(c, o);
    if (pos <= s.size()) {
        s.replace(pos, n1, rep);
        str_assign(c, o, s);
    }
    c.set_ret32(o);
}
void ss_resize_fill(Cpu& c) { // resize(n, ch)
    uint32_t o = c.arg32(0), n = c.arg32(1);
    std::string s = this_get(c, o);
    s.resize(n, (char)c.arg32(2));
    str_assign(c, o, s);
    c.set_ret32(0);
}
void ss_resize(Cpu& c) { // resize(n)
    uint32_t o = c.arg32(0), n = c.arg32(1);
    std::string s = this_get(c, o);
    s.resize(n, '\0');
    str_assign(c, o, s);
    c.set_ret32(0);
}
void ss_check(Cpu& c) { c.set_ret32(c.arg32(1)); } // _M_check returns the (clamped) index
// begin() hands out a writable iterator, so the rep must be private first.
void ss_begin(Cpu& c) {
    ss_leak_hard(c);
    c.set_ret32(this_str(c, c.arg32(0)));
}
void ss_end(Cpu& c) {
    uint32_t p = this_str(c, c.arg32(0));
    c.set_ret32(p + str_len(c, p));
}
void ss_find_cstr_n(Cpu& c) { // find(const char* s, pos, n)
    uint32_t n = c.arg32(3);
    std::string pat(n, 0);
    if (n) {
        c.read_mem(c.arg32(1), &pat[0], n);
    }
    c.set_ret32(gpos(this_get(c, c.arg32(0)).find(pat, hpos(c.arg32(2)))));
}
void ss_find_char(Cpu& c) {
    c.set_ret32(gpos(this_get(c, c.arg32(0)).find((char)c.arg32(1), hpos(c.arg32(2)))));
}
void ss_rfind_char(Cpu& c) {
    c.set_ret32(gpos(this_get(c, c.arg32(0)).rfind((char)c.arg32(1), hpos(c.arg32(2)))));
}
void ss_find_first_not_of(Cpu& c) { // find_first_not_of(const char* s, pos, n)
    uint32_t n = c.arg32(3);
    std::string set(n, 0);
    if (n) {
        c.read_mem(c.arg32(1), &set[0], n);
    }
    c.set_ret32(gpos(this_get(c, c.arg32(0)).find_first_not_of(set, hpos(c.arg32(2)))));
}
void ss_find_last_not_of(Cpu& c) {
    uint32_t n = c.arg32(3);
    std::string set(n, 0);
    if (n) {
        c.read_mem(c.arg32(1), &set[0], n);
    }
    c.set_ret32(gpos(this_get(c, c.arg32(0)).find_last_not_of(set, hpos(c.arg32(2)))));
}
// substr(pos,n) returns by value -> sret: r0=&ret, r1=this, r2=pos, r3=n
void ss_substr(Cpu& c) {
    uint32_t ret = c.arg32(0);
    std::string s = str_get(c, this_str(c, c.arg32(1)));
    uint32_t pos = c.arg32(2), n = c.arg32(3);
    c.write_u32(ret, str_make(c, pos <= s.size() ? s.substr(pos, n) : std::string()));
    c.set_ret32(ret);
}
// erase(first,last) iterators (char*) -> returns iterator
void ss_erase(Cpu& c) {
    uint32_t o = c.arg32(0), first = c.arg32(1), last = c.arg32(2);
    uint32_t p = this_str(c, o);
    std::string s = str_get(c, p);
    uint32_t a = first - p, b = last - p;
    if (a <= s.size() && b <= s.size() && a <= b) {
        s.erase(a, b - a);
    }
    c.set_ret32(str_assign(c, o, s) + a);
}

// ===================== std::_List_node_base =====================
// { _M_next@0, _M_prev@4 }
uint32_t NX(Cpu& c, uint32_t n) { return c.read_u32(n); }
uint32_t PV(Cpu& c, uint32_t n) { return c.read_u32(n + 4); }
void setNX(Cpu& c, uint32_t n, uint32_t v) { c.write_u32(n, v); }
void setPV(Cpu& c, uint32_t n, uint32_t v) { c.write_u32(n + 4, v); }
void lst_hook(Cpu& c) {
    uint32_t self = c.arg32(0), pos = c.arg32(1);
    setNX(c, self, pos);
    setPV(c, self, PV(c, pos));
    setNX(c, PV(c, pos), self);
    setPV(c, pos, self);
    c.set_ret32(0);
}
void lst_unhook(Cpu& c) {
    uint32_t self = c.arg32(0);
    setNX(c, PV(c, self), NX(c, self));
    setPV(c, NX(c, self), PV(c, self));
    c.set_ret32(0);
}
// transfer [first,last) to before self (libstdc++ _List_node_base::transfer)
void lst_transfer(Cpu& c) {
    uint32_t self = c.arg32(0), first = c.arg32(1), last = c.arg32(2);
    if (self == last) {
        c.set_ret32(0);
        return;
    }
    setNX(c, PV(c, last), self);
    setNX(c, PV(c, first), last);
    setNX(c, PV(c, self), first);
    uint32_t tmp = PV(c, self);
    setPV(c, self, PV(c, last));
    setPV(c, last, PV(c, first));
    setPV(c, first, tmp);
    c.set_ret32(0);
}
void lst_swap(Cpu& c) {
    uint32_t x = c.arg32(0), y = c.arg32(1);
    uint32_t xn = NX(c, x), xp = PV(c, x), yn = NX(c, y), yp = PV(c, y);
    if (xn != x) {
        if (yn != y) {
            setNX(c, x, yn);
            setPV(c, x, yp);
            setNX(c, y, xn);
            setPV(c, y, xp);
            setPV(c, NX(c, x), x);
            setNX(c, PV(c, x), x);
            setPV(c, NX(c, y), y);
            setNX(c, PV(c, y), y);
        } else {
            setNX(c, y, xn);
            setPV(c, y, xp);
            setPV(c, NX(c, y), y);
            setNX(c, PV(c, y), y);
            setNX(c, x, x);
            setPV(c, x, x);
        }
    } else if (yn != y) {
        setNX(c, x, yn);
        setPV(c, x, yp);
        setPV(c, NX(c, x), x);
        setNX(c, PV(c, x), x);
        setNX(c, y, y);
        setPV(c, y, y);
    }
    c.set_ret32(0);
}

void throw_noop(Cpu& c) { c.set_ret32(0); }

} // namespace

namespace hle {
void register_stdcxx() {
    register_handler("_ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base", s_inc);
    register_handler("_ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base", s_inc);
    register_handler("_ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base", s_dec);
    register_handler("_ZSt18_Rb_tree_decrementPKSt18_Rb_tree_node_base", s_dec);
    register_handler("_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_", s_insert);
    register_handler("_ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_", s_erase);

    register_handler("_ZNSsC1Ev", ss_default);
    register_handler("_ZNSsC2Ev", ss_default);
    register_handler("_ZNSsC1EPKcRKSaIcE", ss_cstr);
    register_handler("_ZNSsC2EPKcRKSaIcE", ss_cstr);
    register_handler("_ZNSsC1ERKSs", ss_copy);
    register_handler("_ZNSsC2ERKSs", ss_copy);
    register_handler("_ZNSsC1ERKSsjj", ss_copy_sub);
    register_handler("_ZNSsC2ERKSsjj", ss_copy_sub);
    register_handler("_ZNSsC1EjcRKSaIcE", ss_fill_ctor);
    register_handler("_ZNSsC2EjcRKSaIcE", ss_fill_ctor);
    register_handler("_ZNSsC1EPKcjRKSaIcE", ss_cstr_n_ctor);
    register_handler("_ZNSsC2EPKcjRKSaIcE", ss_cstr_n_ctor);
    register_handler("_ZNSsD1Ev", ss_dtor);
    register_handler("_ZNSsD2Ev", ss_dtor);
    register_handler("_ZNSs6assignEPKcj", ss_assign_cstr_n);
    register_handler("_ZNSs6assignERKSs", ss_assign_copy);
    register_handler("_ZNSsaSEPKc", ss_assign_cstr);
    register_handler("_ZNSsaSERKSs", ss_assign_copy);
    register_handler("_ZNKSs4sizeEv", ss_size);
    register_handler("_ZNKSs6lengthEv", ss_size);
    register_handler("_ZNSsixEj", ss_index);
    register_handler("_ZNKSs7compareEPKc", ss_compare_cstr);
    register_handler("_ZNKSs7compareERKSs", ss_compare);
    register_handler("_ZNSs6assignEPKc", ss_assign_cstr);
    register_handler("_ZNSsaSEc", ss_assign_char);
    register_handler("_ZNSs6appendEPKc", ss_append_cstr);
    register_handler("_ZNSspLEPKc", ss_append_cstr);
    register_handler("_ZNSs6appendERKSs", ss_append_copy);
    register_handler("_ZNSspLERKSs", ss_append_copy);
    register_handler("_ZNSs6appendEPKcj", ss_append_cstr_n);
    register_handler("_ZNSs6appendEjc", ss_append_fill);
    register_handler("_ZNSs9push_backEc", ss_push_back);
    register_handler("_ZNSspLEc", ss_push_back);
    register_handler("_ZNSs7_M_leakEv", ss_leak_hard);
    register_handler("_ZNSs12_M_leak_hardEv", ss_leak_hard);
    register_handler("_ZNSs4_Rep10_M_destroyERKSaIcE", rep_destroy);
    register_handler("_ZNSs7reserveEj", ss_reserve);
    register_handler("_ZNSs9_M_mutateEjjj", ss_mutate);
    register_handler("_ZNSs14_M_replace_auxEjjjc", ss_replace_aux);
    register_handler("_ZNSs7replaceEjjPKcj", ss_replace_cstr_n);
    register_handler("_ZNSs6resizeEjc", ss_resize_fill);
    register_handler("_ZNSs6resizeEj", ss_resize);
    register_handler("_ZNKSs8_M_checkEjPKc", ss_check);
    register_handler("_ZNSs5beginEv", ss_begin);
    register_handler("_ZNSs3endEv", ss_end);
    register_handler("_ZNKSs4findEPKcjj", ss_find_cstr_n);
    register_handler("_ZNKSs4findEcj", ss_find_char);
    register_handler("_ZNKSs5rfindEcj", ss_rfind_char);
    register_handler("_ZNKSs17find_first_not_ofEPKcjj", ss_find_first_not_of);
    register_handler("_ZNKSs16find_last_not_ofEPKcjj", ss_find_last_not_of);
    register_handler("_ZNKSs6substrEjj", ss_substr);
    register_handler("_ZNSs5eraseEN9__gnu_cxx17__normal_iteratorIPcSsEES2_", ss_erase);

    register_handler("_ZNSt15_List_node_base4hookEPS_", lst_hook);
    register_handler("_ZNSt15_List_node_base6unhookEv", lst_unhook);
    register_handler("_ZNSt15_List_node_base8transferEPS_S0_", lst_transfer);
    register_handler("_ZNSt15_List_node_base4swapERS_S0_", lst_swap);

    register_handler("_ZSt17__throw_bad_allocv", throw_noop);
    register_handler("_ZSt20__throw_length_errorPKc", throw_noop);
}
} // namespace hle
