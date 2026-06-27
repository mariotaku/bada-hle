#include "cpu.h"
#include "dispatch.h"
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
// Implemented EAGER (deep copy, no real sharing); _Rep kept valid for inlined access.
uint32_t str_len(Cpu& c, uint32_t p) { return p ? c.read_u32(p - 12) : 0; }
std::string str_get(Cpu& c, uint32_t p) {
    uint32_t n = str_len(c, p);
    std::string s(n, 0);
    if (n) {
        c.read_mem(p, &s[0], n);
    }
    return s;
}
uint32_t str_make(Cpu& c, const std::string& s) {
    uint32_t n = s.size(), rep = c.alloc(12 + n + 1, 4);
    c.write_u32(rep, n);
    c.write_u32(rep + 4, n);
    c.write_u32(rep + 8, 0);
    uint32_t p = rep + 12;
    if (n) {
        c.write_mem(p, s.data(), n);
    }
    uint8_t z = 0;
    c.write_mem(p + n, &z, 1);
    return p;
}
uint32_t this_str(Cpu& c, uint32_t obj) { return c.read_u32(obj); } // _M_p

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
void ss_dtor(Cpu& c) { c.set_ret32(0); }
void ss_assign_cstr_n(Cpu& c) {
    uint32_t o = c.arg32(0), p = c.arg32(1), n = c.arg32(2);
    std::string s(n, 0);
    if (n) {
        c.read_mem(p, &s[0], n);
    }
    c.write_u32(o, str_make(c, s));
    c.set_ret32(o);
}
void ss_assign_copy(Cpu& c) {
    uint32_t o = c.arg32(0);
    c.write_u32(o, str_make(c, str_get(c, this_str(c, c.arg32(1)))));
    c.set_ret32(o);
}
void ss_assign_cstr(Cpu& c) {
    uint32_t o = c.arg32(0);
    c.write_u32(o, str_make(c, c.read_cstr(c.arg32(1))));
    c.set_ret32(o);
}
void ss_size(Cpu& c) { c.set_ret32(str_len(c, this_str(c, c.arg32(0)))); }
void ss_index(Cpu& c) { c.set_ret32(this_str(c, c.arg32(0)) + c.arg32(1)); } // char&
void ss_compare_cstr(Cpu& c) { c.set_ret32((uint32_t)str_get(c, this_str(c, c.arg32(0))).compare(c.read_cstr(c.arg32(1)))); }
void ss_compare(Cpu& c) { c.set_ret32((uint32_t)str_get(c, this_str(c, c.arg32(0))).compare(str_get(c, this_str(c, c.arg32(1))))); }
void ss_append_cstr(Cpu& c) {
    uint32_t o = c.arg32(0);
    c.write_u32(o, str_make(c, str_get(c, this_str(c, o)) + c.read_cstr(c.arg32(1))));
    c.set_ret32(o);
}
void ss_leak(Cpu& c) { c.set_ret32(0); }           // eager: always unshared
void ss_check(Cpu& c) { c.set_ret32(c.arg32(1)); } // _M_check returns the (clamped) index
void ss_end(Cpu& c) {
    uint32_t p = this_str(c, c.arg32(0));
    c.set_ret32(p + str_len(c, p));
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
    c.write_u32(o, str_make(c, s));
    c.set_ret32(this_str(c, o));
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
    register_handler("_ZNSs6appendEPKc", ss_append_cstr);
    register_handler("_ZNSspLEPKc", ss_append_cstr);
    register_handler("_ZNSs7_M_leakEv", ss_leak);
    register_handler("_ZNKSs8_M_checkEjPKc", ss_check);
    register_handler("_ZNSs3endEv", ss_end);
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
