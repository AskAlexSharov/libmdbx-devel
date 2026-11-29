/// \copyright Copyright (c) 2015-2026 Леонид Юрьев aka Leonid Yuriev <leo@yuriev.ru>. All Rights Reserved.
///
/// Part of the libmdbx test suite and its supporting infrastructure, which is licensed under the non-free
/// Test Suite Proprietary License: the full license text is in the `tests/LICENCE` file of this repository.
/// The Apache-2.0 license that governs the libmdbx library sources does NOT apply to this file.
///
/// The software is provided "AS IS", without warranty of any kind, express or implied, including but not
/// limited to the warranties of merchantability, fitness for a particular purpose and non infringement.
/// In no event shall the authors or copyright holders be liable for any claim, damages or other liability,
/// whether in an action of contract, tort or otherwise, arising from, out of or in connection with the
/// software or the use or other dealings in the software.
///
/// \author Леонид Юрьев aka Leonid Yuriev <leo@yuriev.ru> \date 2026
/// \author Alkoyd <alkoyd@symbolsyndicate.us> \date 2026

// Measuring program for docs/engineering/cursor-mechanics.md.
//
// For every combination of table, starting state, operation and argument case it brings a cursor into
// the starting state with public API calls only, runs the operation, and records the resulting state
// with the probe set (on mdbx_cursor_copy() copies, so the probes do not move the cursor under test).
// It PRINTS one line per scenario and does NOT assert today's behaviour: only the setup steps are
// asserted. Lines start with `CM|`.
//
// Three tests:
//   1. mechanics_measure.get_matrix   - every MDBX_cursor_op x every starting state x argument cases;
//   2. mechanics_measure.put_del      - post-states of mdbx_cursor_put()/mdbx_cursor_del();
//   3. mechanics_measure.multicursor  - cross-cursor effects of mutations and structural events
//                                       (split/merge/rebalance/empty-tree/nested-txn/txn-end);
// based on the contract-measure.c++ measuring program by Alkoyd (branch contract/cursor).

#include "../env-guard.h++"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../test-env.h++"

namespace {

const char *const kDb = "mechanics-measure.mdbx";

// ---------------------------------------------------------------------------------------------
// Small helpers

std::string rcname(int rc) {
  if (rc == MDBX_SUCCESS)
    return "OK";
  if (rc == MDBX_NOTFOUND)
    return "NOTFOUND";
  if (rc == MDBX_ENODATA)
    return "ENODATA";
  if (rc == MDBX_RESULT_TRUE)
    return "TRUE";
  if (rc == MDBX_RESULT_FALSE)
    return "FALSE";
  if (rc == MDBX_EINVAL)
    return "EINVAL";
  if (rc == MDBX_BAD_VALSIZE)
    return "BAD_VALSIZE";
  if (rc == MDBX_EBADSIGN)
    return "EBADSIGN";
  if (rc == MDBX_KEYEXIST)
    return "KEYEXIST";
  if (rc == MDBX_EKEYMISMATCH)
    return "EKEYMISMATCH";
  if (rc == MDBX_INCOMPATIBLE)
    return "INCOMPATIBLE";
  return "rc" + std::to_string(rc);
}

std::string show(const MDBX_val &v) {
  if (!v.iov_base || !v.iov_len)
    return "";
  const std::string s(static_cast<const char *>(v.iov_base), v.iov_len);
  // keys are short; long values are shown as the first byte, a tilde and the length
  if (s.size() <= 8)
    return s;
  return s.substr(0, 1) + "~" + std::to_string(s.size());
}

MDBX_val val_of(const std::string &s) {
  MDBX_val v;
  v.iov_base = const_cast<char *>(s.data());
  v.iov_len = s.size();
  return v;
}

// ---------------------------------------------------------------------------------------------
// Tables

struct table {
  const char *name;
  bool dup;
  bool empty;
  std::vector<std::string> keys;
  std::vector<int> nvals; // values per key (dup tables)
  size_t pad;             // value padding
  MDBX_dbi dbi = 0;
  unsigned depth = 0;

  std::string value(size_t, int vi) const { return std::string(1, char('a' + vi)) + std::string(pad, 'p'); }
  std::string value_between_b_and_c() const { return "b" + std::string(pad, 'p') + "~"; }
  size_t n() const { return keys.size(); }
};

std::string make_key(size_t i) {
  char buf[16];
  snprintf(buf, sizeof(buf), "k%05zu", i);
  return buf;
}

table make_table(const char *name, bool dup, size_t count, size_t pad) {
  table t;
  t.name = name;
  t.dup = dup;
  t.empty = count == 0;
  t.pad = pad;
  for (size_t i = 0; i < count; ++i) {
    t.keys.push_back(make_key((i + 1) * 10));
    t.nvals.push_back(dup ? ((i + 1 == count || (i & 1)) ? 3 : 1) : 1);
  }
  return t;
}

void fill(MDBX_txn *txn, const table &t) {
  for (size_t i = 0; i < t.n(); ++i) {
    MDBX_val k = val_of(t.keys[i]);
    for (int v = 0; v < t.nvals[i]; ++v) {
      const std::string s = t.value(i, v);
      MDBX_val d = val_of(s);
      ASSERT_EQ(mdbx_put(txn, t.dbi, &k, &d, MDBX_UPSERT), MDBX_SUCCESS);
    }
  }
}

// ---------------------------------------------------------------------------------------------
// Probe set and the state classifier

struct probes {
  std::string eof, first, last, fdup, ldup, gc, next, prev;
};

std::string tf(int rc) {
  if (rc == MDBX_RESULT_TRUE)
    return "T";
  if (rc == MDBX_RESULT_FALSE)
    return "F";
  return rcname(rc);
}

template <typename F> std::string on_copy(const MDBX_cursor *src, F &&f) {
  MDBX_cursor *c = mdbx_cursor_create(nullptr);
  if (!c)
    return "nocursor";
  std::string r;
  const int rc = mdbx_cursor_copy(src, c);
  if (rc != MDBX_SUCCESS)
    r = "copy:" + rcname(rc);
  else
    r = f(c);
  mdbx_cursor_close(c);
  return r;
}

std::string get_rec(const MDBX_cursor *src, MDBX_cursor_op op) {
  return on_copy(src, [&](MDBX_cursor *c) {
    MDBX_val k = {nullptr, 0}, d = {nullptr, 0};
    const int rc = mdbx_cursor_get(c, &k, &d, op);
    return rc == MDBX_SUCCESS ? "{" + show(k) + "/" + show(d) + "}" : rcname(rc);
  });
}

probes probe(const MDBX_cursor *src) {
  probes p;
  p.eof = on_copy(src, [](MDBX_cursor *c) { return tf(mdbx_cursor_eof(c)); });
  p.first = on_copy(src, [](MDBX_cursor *c) { return tf(mdbx_cursor_on_first(c)); });
  p.last = on_copy(src, [](MDBX_cursor *c) { return tf(mdbx_cursor_on_last(c)); });
  p.fdup = on_copy(src, [](MDBX_cursor *c) { return tf(mdbx_cursor_on_first_dup(c)); });
  p.ldup = on_copy(src, [](MDBX_cursor *c) { return tf(mdbx_cursor_on_last_dup(c)); });
  p.gc = get_rec(src, MDBX_GET_CURRENT);
  p.next = get_rec(src, MDBX_NEXT);
  p.prev = get_rec(src, MDBX_PREV);
  return p;
}

bool is_rec(const std::string &s) { return !s.empty() && s[0] == '{'; }

// Maps the observation to the cursor-mechanics document's state names.
std::string classify(const probes &p, bool dup) {
  if (p.gc == "EINVAL" && p.next == "EINVAL" && p.prev == "EINVAL")
    return "U";
  if (p.eof.rfind("copy:", 0) == 0)
    return "U#"; // unbound after the transaction end: even mdbx_cursor_copy() refuses
  std::string st;
  if (p.eof == "T") {
    if (p.gc == "ENODATA") {
      if (p.next == "ENODATA" && p.prev == "ENODATA")
        st = (p.first == "T" && p.last == "T") ? "P-or-H" : "H"; // both TRUE: an empty stack or a one-key page
      else if (is_rec(p.next) && is_rec(p.prev))
        st = "N";
      else if (p.next == "NOTFOUND" && p.prev == "NOTFOUND")
        st = "N-or-D0"; // N on an empty table, or D0: the probes cannot tell them apart
      else if (p.next == "NOTFOUND" && is_rec(p.prev))
        st = "Xa-ed"; // past-end on a dup couple: GET_CURRENT says ENODATA, PREV re-enters the last record
    } else if (p.gc == "NOTFOUND") {
      if (p.next == "NOTFOUND" && is_rec(p.prev))
        st = "Xa";
    } else if (is_rec(p.gc)) {
      if (p.next == "NOTFOUND")
        st = (p.prev == p.gc) ? "Xb" : "E";
    }
  } else if (p.eof == "F") {
    if (is_rec(p.gc))
      st = (p.next == p.gc) ? "D" : "R";
    else if (p.gc == "NOTFOUND" && is_rec(p.prev))
      return is_rec(p.next) ? "Vx" : "Vx-or-Vt(last key)"; // dup tables only: past the last value of the key
  }
  if (st.empty())
    return "unmatched";
  if (dup && (st == "R" || st == "E" || st == "D" || st == "Xb")) {
    if (p.fdup == "T" && p.ldup == "T")
      st += ".Vs";
    else if (p.fdup == "T" && p.ldup == "F")
      st += ".V1";
    else if (p.fdup == "F" && p.ldup == "F")
      st += ".Vm";
    else if (p.fdup == "F" && p.ldup == "T")
      st += ".Vn";
  }
  return st;
}

std::string raw(const probes &p) {
  return "eof=" + p.eof + " first=" + p.first + " last=" + p.last + " fdup=" + p.fdup + " ldup=" + p.ldup +
         " GC=" + p.gc + " NEXT=" + p.next + " PREV=" + p.prev;
}

// ---------------------------------------------------------------------------------------------
// Starting states

struct start {
  const char *name;
  const char *intended; // the document's state name this recipe aims at
  bool anchored;        // the cursor keeps a position (not N, P, D0)
  bool rightmost;       // the anchor is on the rightmost leaf page
  bool for_dup_only;
  bool for_nonempty_only;
  bool one_only;                                         // only for the single-record tables
  bool (*run)(MDBX_txn *, MDBX_cursor *, const table &); // returns false if a setup step failed
};

int cget(MDBX_cursor *c, MDBX_cursor_op op, const std::string &key, const std::string *data = nullptr) {
  MDBX_val k = val_of(key), d = {nullptr, 0};
  if (data)
    d = val_of(*data);
  return mdbx_cursor_get(c, &k, &d, op);
}

int cmove(MDBX_cursor *c, MDBX_cursor_op op) {
  MDBX_val k = {nullptr, 0}, d = {nullptr, 0};
  return mdbx_cursor_get(c, &k, &d, op);
}

const std::string kHigh = "k99999";
const std::string kLow = "k00005";

std::string mid_miss(const table &t) {
  size_t v = 0;
  sscanf(t.keys[t.n() / 2].c_str() + 1, "%zu", &v);
  return make_key(v + 5);
}

#define OK_(x) ((x) == MDBX_SUCCESS)

bool st_new(MDBX_txn *, MDBX_cursor *, const table &) { return true; }

bool st_P(MDBX_txn *txn, MDBX_cursor *c, const table &t) {
  if (!OK_(cget(c, MDBX_SET, t.keys[t.n() / 2])))
    return false;
  if (!OK_(mdbx_drop(txn, t.dbi, false)))
    return false;
  for (size_t i = 0; i < t.n(); ++i) {
    MDBX_val k = val_of(t.keys[i]);
    for (int v = 0; v < t.nvals[i]; ++v) {
      const std::string s = t.value(i, v);
      MDBX_val d = val_of(s);
      if (!OK_(mdbx_put(txn, t.dbi, &k, &d, MDBX_UPSERT)))
        return false;
    }
  }
  return true;
}

bool st_Hlo(MDBX_txn *, MDBX_cursor *c, const table &) { return cget(c, MDBX_SET, kLow) == MDBX_NOTFOUND; }
bool st_Hmid(MDBX_txn *, MDBX_cursor *c, const table &t) { return cget(c, MDBX_SET, mid_miss(t)) == MDBX_NOTFOUND; }
bool st_Hhi(MDBX_txn *, MDBX_cursor *c, const table &) { return cget(c, MDBX_SET, kHigh) == MDBX_NOTFOUND; }

bool st_Rf(MDBX_txn *, MDBX_cursor *c, const table &t) { return OK_(cget(c, MDBX_SET, t.keys[0])); }
bool st_Rm(MDBX_txn *, MDBX_cursor *c, const table &t) { return OK_(cget(c, MDBX_SET, t.keys[t.n() / 2])); }
bool st_Rr(MDBX_txn *, MDBX_cursor *c, const table &t) { return OK_(cget(c, MDBX_SET, t.keys[t.n() - 2])); }
bool st_Rl(MDBX_txn *, MDBX_cursor *c, const table &t) { return OK_(cget(c, MDBX_SET, t.keys[t.n() - 1])); }

bool st_Elast(MDBX_txn *, MDBX_cursor *c, const table &) { return OK_(cmove(c, MDBX_LAST)); }
bool st_Enext(MDBX_txn *, MDBX_cursor *c, const table &) {
  return OK_(cmove(c, MDBX_LAST)) && cmove(c, MDBX_NEXT) == MDBX_NOTFOUND;
}
bool st_EnextRl(MDBX_txn *, MDBX_cursor *c, const table &t) {
  return OK_(cget(c, MDBX_SET, t.keys[t.n() - 1])) && (!t.dup || OK_(cmove(c, MDBX_LAST_DUP))) &&
         cmove(c, MDBX_NEXT) == MDBX_NOTFOUND;
}

bool st_XrN(MDBX_txn *, MDBX_cursor *c, const table &) { return cget(c, MDBX_SET_RANGE, kHigh) == MDBX_NOTFOUND; }
bool st_XrRl(MDBX_txn *, MDBX_cursor *c, const table &t) {
  return OK_(cget(c, MDBX_SET, t.keys[t.n() - 1])) && cget(c, MDBX_SET_RANGE, kHigh) == MDBX_NOTFOUND;
}
bool st_XrRf(MDBX_txn *, MDBX_cursor *c, const table &t) {
  return OK_(cget(c, MDBX_SET, t.keys[0])) && cget(c, MDBX_SET_RANGE, kHigh) == MDBX_NOTFOUND;
}
bool st_XubL(MDBX_txn *, MDBX_cursor *c, const table &t) {
  // exact pair of the very last record, then SET_UPPERBOUND: nothing greater
  const std::string &k = t.keys[t.n() - 1];
  const std::string d = t.value(t.n() - 1, t.nvals[t.n() - 1] - 1);
  MDBX_val kk = val_of(k), dd = val_of(d);
  return mdbx_cursor_get(c, &kk, &dd, MDBX_SET_UPPERBOUND) == MDBX_NOTFOUND;
}

bool del_(MDBX_cursor *c, const table &t) { return OK_(mdbx_cursor_del(c, t.dup ? MDBX_ALLDUPS : MDBX_CURRENT)); }
bool st_Dmid(MDBX_txn *, MDBX_cursor *c, const table &t) {
  return OK_(cget(c, MDBX_SET, t.keys[t.n() / 2])) && del_(c, t);
}
bool st_Dfirst(MDBX_txn *, MDBX_cursor *c, const table &t) { return OK_(cget(c, MDBX_SET, t.keys[0])) && del_(c, t); }
bool st_Dlast(MDBX_txn *, MDBX_cursor *c, const table &t) {
  return OK_(cget(c, MDBX_SET, t.keys[t.n() - 1])) && del_(c, t);
}

// DUPSORT value axis (keys[1] has three values, so does the last key)
bool st_Rv1(MDBX_txn *, MDBX_cursor *c, const table &t) { return OK_(cget(c, MDBX_SET, t.keys[1])); }
bool st_Rvm(MDBX_txn *, MDBX_cursor *c, const table &t) {
  return OK_(cget(c, MDBX_SET, t.keys[1])) && OK_(cmove(c, MDBX_NEXT_DUP));
}
bool st_Rvn(MDBX_txn *, MDBX_cursor *c, const table &t) {
  return OK_(cget(c, MDBX_SET, t.keys[1])) && OK_(cmove(c, MDBX_LAST_DUP));
}
bool st_Rvs(MDBX_txn *, MDBX_cursor *c, const table &t) { return OK_(cget(c, MDBX_SET, t.keys[0])); }
bool st_RvnLast(MDBX_txn *, MDBX_cursor *c, const table &t) {
  return OK_(cget(c, MDBX_SET, t.keys[t.n() - 1])) && OK_(cmove(c, MDBX_LAST_DUP));
}
bool st_Vd(MDBX_txn *, MDBX_cursor *c, const table &t) {
  return OK_(cget(c, MDBX_SET, t.keys[1])) && OK_(cmove(c, MDBX_NEXT_DUP)) && OK_(mdbx_cursor_del(c, MDBX_CURRENT));
}
bool st_Vt(MDBX_txn *, MDBX_cursor *c, const table &t) {
  return OK_(cget(c, MDBX_SET, t.keys[1])) && OK_(cmove(c, MDBX_LAST_DUP)) && OK_(mdbx_cursor_del(c, MDBX_CURRENT));
}
bool st_VtLast(MDBX_txn *, MDBX_cursor *c, const table &t) {
  return OK_(cget(c, MDBX_SET, t.keys[t.n() - 1])) && OK_(cmove(c, MDBX_LAST_DUP)) &&
         OK_(mdbx_cursor_del(c, MDBX_CURRENT));
}
bool vx(MDBX_cursor *c, const table &t, size_t ki) {
  if (!OK_(cget(c, MDBX_SET, t.keys[ki])))
    return false;
  // a miss of the exact pair search among the values of an existing key
  const std::string btw = t.value_between_b_and_c();
  return cget(c, MDBX_TO_PAIR_EQUAL, t.keys[ki], &btw) == MDBX_NOTFOUND;
}
bool st_Vx(MDBX_txn *, MDBX_cursor *c, const table &t) { return vx(c, t, 1); }
bool st_VxLast(MDBX_txn *, MDBX_cursor *c, const table &t) { return vx(c, t, t.n() - 1); }

bool st_D0(MDBX_txn *, MDBX_cursor *c, const table &t) { return OK_(cget(c, MDBX_SET, t.keys[0])) && del_(c, t); }

//                                                  name        int  anch  rmost dup    nonempty one
const start kStarts[] = {
    {"N", "N", false, false, false, false, false, st_new},
    {"P", "P", false, false, false, true, false, st_P},
    {"Hlo", "H", true, false, false, true, false, st_Hlo},
    {"Hmid", "H", true, false, false, true, false, st_Hmid},
    {"Hhi", "H", true, true, false, true, false, st_Hhi},
    {"Rfirst", "R", true, false, false, true, false, st_Rf},
    {"Rmid", "R", true, false, false, true, false, st_Rm},
    {"Rnearlast", "R", true, true, false, true, false, st_Rr},
    {"Rlast", "R", true, true, false, true, false, st_Rl},
    {"E_afterLAST", "E", true, true, false, true, false, st_Elast},
    {"E_afterNEXT", "E", true, true, false, true, false, st_Enext},
    {"E_afterNEXT_Rlast", "E", true, true, false, true, false, st_EnextRl},
    {"Xr_fromN", "Xa/Xb", true, true, false, true, false, st_XrN},
    {"Xr_fromRlast", "Xa/Xb", true, true, false, true, false, st_XrRl},
    {"Xr_fromRfirst", "Xa/Xb", true, true, false, true, false, st_XrRf},
    {"Xub_lastrec", "Xb", true, true, false, true, false, st_XubL},
    {"Dmid", "D", true, false, false, true, false, st_Dmid},
    {"Dfirst", "D", true, false, false, true, false, st_Dfirst},
    {"Dlast", "Xb", true, true, false, true, false, st_Dlast},
    {"Rv1", "R.V1", true, false, true, true, false, st_Rv1},
    {"Rvm", "R.Vm", true, false, true, true, false, st_Rvm},
    {"Rvn", "R.Vn", true, false, true, true, false, st_Rvn},
    {"Rvs", "R.Vs", true, false, true, true, false, st_Rvs},
    {"RvnLastKey", "R.Vn", true, true, true, true, false, st_RvnLast},
    {"Vd", "R.Vd", true, false, true, true, false, st_Vd},
    {"Vt", "R.Vt", true, false, true, true, false, st_Vt},
    {"VtLastKey", "R.Vt", true, true, true, true, false, st_VtLast},
    {"Vx", "R.Vx", true, false, true, true, false, st_Vx},
    {"VxLastKey", "R.Vx", true, true, true, true, false, st_VxLast},
    {"D0", "D0", false, false, false, true, true, st_D0},
};

// ---------------------------------------------------------------------------------------------
// Operations: the full MDBX_cursor_op matrix

struct opinfo {
  MDBX_cursor_op op;
  const char *name;
  bool dup_only;      // meaningful only on DUPSORT tables
  bool dupfixed_only; // requires MDBX_DUPFIXED
  bool key_required;  // EINVAL when the key argument is NULL
  bool data_required; // EINVAL when the data argument is NULL
  bool value_family;  // the data argument is a sought value (pair/value families)
};

const opinfo kOps[] = {
    {MDBX_GET_CURRENT, "GET_CURRENT", false, false, false, false, false},
    {MDBX_FIRST, "FIRST", false, false, false, false, false},
    {MDBX_FIRST_DUP, "FIRST_DUP", true, false, false, true, false},
    {MDBX_LAST, "LAST", false, false, false, false, false},
    {MDBX_LAST_DUP, "LAST_DUP", true, false, false, true, false},
    {MDBX_NEXT, "NEXT", false, false, false, false, false},
    {MDBX_NEXT_DUP, "NEXT_DUP", true, false, false, false, false},
    {MDBX_NEXT_NODUP, "NEXT_NODUP", false, false, false, false, false},
    {MDBX_PREV, "PREV", false, false, false, false, false},
    {MDBX_PREV_DUP, "PREV_DUP", true, false, false, false, false},
    {MDBX_PREV_NODUP, "PREV_NODUP", false, false, false, false, false},
    {MDBX_SET, "SET", false, false, true, false, false},
    {MDBX_SET_KEY, "SET_KEY", false, false, true, false, false},
    {MDBX_SET_RANGE, "SET_RANGE", false, false, true, false, false},
    {MDBX_GET_BOTH, "GET_BOTH", true, false, true, true, true},
    {MDBX_GET_BOTH_RANGE, "GET_BOTH_RANGE", true, false, true, true, true},
    {MDBX_GET_MULTIPLE, "GET_MULTIPLE", true, true, false, true, false},
    {MDBX_NEXT_MULTIPLE, "NEXT_MULTIPLE", true, true, false, true, false},
    {MDBX_PREV_MULTIPLE, "PREV_MULTIPLE", true, true, false, true, false},
    {MDBX_SEEK_AND_GET_MULTIPLE, "SEEK_AND_GET_MULTIPLE", true, true, true, true, false},
    {MDBX_SET_LOWERBOUND, "SET_LOWERBOUND", false, false, true, true, false},
    {MDBX_SET_UPPERBOUND, "SET_UPPERBOUND", false, false, true, true, false},
    {MDBX_TO_KEY_LESSER_THAN, "TO_KEY_LESSER_THAN", false, false, true, false, false},
    {MDBX_TO_KEY_LESSER_OR_EQUAL, "TO_KEY_LESSER_OR_EQUAL", false, false, true, false, false},
    {MDBX_TO_KEY_EQUAL, "TO_KEY_EQUAL", false, false, true, false, false},
    {MDBX_TO_KEY_GREATER_OR_EQUAL, "TO_KEY_GREATER_OR_EQUAL", false, false, true, false, false},
    {MDBX_TO_KEY_GREATER_THAN, "TO_KEY_GREATER_THAN", false, false, true, false, false},
    {MDBX_TO_EXACT_KEY_VALUE_LESSER_THAN, "TO_EXACT_KEY_VALUE_LESSER_THAN", true, false, true, true, true},
    {MDBX_TO_EXACT_KEY_VALUE_LESSER_OR_EQUAL, "TO_EXACT_KEY_VALUE_LESSER_OR_EQUAL", true, false, true, true, true},
    {MDBX_TO_EXACT_KEY_VALUE_EQUAL, "TO_EXACT_KEY_VALUE_EQUAL", true, false, true, true, true},
    {MDBX_TO_EXACT_KEY_VALUE_GREATER_OR_EQUAL, "TO_EXACT_KEY_VALUE_GREATER_OR_EQUAL", true, false, true, true, true},
    {MDBX_TO_EXACT_KEY_VALUE_GREATER_THAN, "TO_EXACT_KEY_VALUE_GREATER_THAN", true, false, true, true, true},
    {MDBX_TO_PAIR_LESSER_THAN, "TO_PAIR_LESSER_THAN", true, false, true, true, true},
    {MDBX_TO_PAIR_LESSER_OR_EQUAL, "TO_PAIR_LESSER_OR_EQUAL", true, false, true, true, true},
    {MDBX_TO_PAIR_EQUAL, "TO_PAIR_EQUAL", true, false, true, true, true},
    {MDBX_TO_PAIR_GREATER_OR_EQUAL, "TO_PAIR_GREATER_OR_EQUAL", true, false, true, true, true},
    {MDBX_TO_PAIR_GREATER_THAN, "TO_PAIR_GREATER_THAN", true, false, true, true, true},
};

// ---------------------------------------------------------------------------------------------
// Calls

enum class cls {
  HIT,       // an existing key (value families: an existing pair)
  GT,        // absent key, a greater one exists (value families: pair absent, a greater pair exists)
  GTV,       // dup: the key exists, the value is greater than all of its values, a next key exists
  PAST,      // greater than the last key
  PASTV,     // dup: the last key, the value is greater than all of its values
  LASTHIT,   // the very last record
  NOKEY,     // a relative op: no key argument at all
  NULLKEY,   // key parameter is NULL
  BADKEY,    // key longer than the limit
  DATA_NULL, // the data parameter is NULL
  DATA_PTR0, // the data parameter points to a value with a NULL pointer
};

struct call {
  std::string label;
  cls c;
  bool key_null = false;
  std::string key;
  bool data_null = false;
  bool data_ptr0 = false;
  bool has_data = false;
  std::string data;
};

std::vector<call> make_calls(const opinfo &o, const table &t, size_t maxkey) {
  std::vector<call> v;
  auto add = [&](const char *label, cls c, std::string key, const std::string *data = nullptr) {
    call x;
    x.label = label;
    x.c = c;
    x.key = std::move(key);
    if (data) {
      x.has_data = true;
      x.data = *data;
    }
    v.push_back(std::move(x));
  };
  const bool pairs = o.value_family;
  const std::string midk = t.empty ? make_key(30) : t.keys[t.n() / 2];
  const std::string k1 = t.n() >= 2 ? t.keys[1] : t.empty ? make_key(20) : t.keys[0];
  const std::string lastk = t.empty ? make_key(30) : t.keys[t.n() - 1];
  const std::string kmiss = t.empty ? make_key(35) : mid_miss(t);
  const std::string zero = "";
  const std::string zz = "z";
  const std::string a = t.empty ? "a" : t.value(0, 0);

  if (o.dupfixed_only && !t.dup) {
    // MULTIPLE family on a plain table: keep only the INCOMPATIBLE probe
    call x;
    x.label = "plain_table";
    x.c = cls::HIT;
    x.key = midk;
    v.push_back(x);
    return v;
  }

  if (!o.key_required && !o.dup_only && !o.value_family) {
    // relative and current-position ops: no arguments
    add("plain", cls::NOKEY, "");
    return v;
  }

  if (pairs) {
    // the pair/value families and LB/UB on a dup table
    const std::string b = t.value(1, 1), c = t.value(1, 2), btw = t.value_between_b_and_c();
    if (!t.empty) {
      add("hit_pair_single", cls::HIT, midk, &a);
      add("hit_pair_multi_mid", cls::HIT, k1, &b);
      add("hit_pair_multi_last", cls::HIT, k1, &c);
      add("pair_between_values", cls::GT, k1, &btw);
      add("key_hit_value_below_all", cls::HIT, k1, &zero);
      add("key_hit_value_above_all", cls::GTV, k1, &zz);
      add("last_key_value_above_all", cls::PASTV, lastk, &zz);
      add("last_record_pair", o.op == MDBX_SET_UPPERBOUND ? cls::LASTHIT : cls::HIT, lastk, &a);
    }
    add("miss_low", cls::GT, kLow, &a);
    add("miss_mid", cls::GT, kmiss, &a);
    add("miss_high", cls::PAST, kHigh, &a);
    // "last_record_pair" must carry the real last value of the last key
    for (auto &x : v)
      if (x.label == "last_record_pair")
        x.data = t.empty ? a : t.value(t.n() - 1, t.nvals[t.n() - 1] - 1);
  } else {
    // LB/UB on a plain table still need a data parameter; the value is ignored for the search
    const std::string *d = (o.op == MDBX_SET_LOWERBOUND || o.op == MDBX_SET_UPPERBOUND) ? &zero : nullptr;
    add("hit_mid", cls::HIT, midk, d);
    add("hit_last", o.op == MDBX_SET_UPPERBOUND ? cls::LASTHIT : cls::HIT, lastk, d);
    add("miss_low", cls::GT, kLow, d);
    add("miss_mid", cls::GT, kmiss, d);
    add("miss_high", cls::PAST, kHigh, d);
    if (t.dup && !t.empty && (o.op == MDBX_SET || o.op == MDBX_SET_KEY || o.op == MDBX_SET_RANGE))
      add("hit_multi", cls::HIT, k1, d);
  }

  // API-caused errors
  if (o.key_required) {
    call x;
    x.label = "key_NULL";
    x.c = cls::NULLKEY;
    x.key_null = true;
    x.has_data = pairs || o.op == MDBX_SET_LOWERBOUND || o.op == MDBX_SET_UPPERBOUND;
    x.data = a;
    v.push_back(x);
    call y;
    y.label = "key_too_long";
    y.c = cls::BADKEY;
    y.key = std::string(maxkey + 1, 'k');
    y.has_data = x.has_data;
    y.data = a;
    v.push_back(y);
  }
  if (o.data_required && !o.dupfixed_only) {
    call x;
    x.label = "data_NULL";
    x.c = cls::DATA_NULL;
    x.key = midk;
    x.data_null = true;
    v.push_back(x);
  }
  if (o.op == MDBX_SET_LOWERBOUND && t.dup && !t.empty) {
    call x;
    x.label = "data_ptr_NULL";
    x.c = cls::DATA_PTR0;
    x.key = k1;
    x.data_ptr0 = true;
    x.has_data = true;
    v.push_back(x);
  }
  if (o.dupfixed_only && t.dup) {
    call x;
    x.label = "data_NULL";
    x.c = cls::DATA_NULL;
    x.key = midk;
    x.data_null = true;
    v.push_back(x);
  }
  return v;
}

// ---------------------------------------------------------------------------------------------
// The runner

struct setup_ctx {
  MDBX_env *env = nullptr;
  std::vector<table> tabs;
  size_t maxkey_plain = 0, maxkey_dup = 0;
  int setup_failures = 0;
  int scenarios = 0;

  ~setup_ctx() {
    if (env)
      mdbx_env_close(env);
  }

  bool open_env(const char *db) {
    if (mdbx_env_create(&env) != MDBX_SUCCESS)
      return false;
    if (mdbx_env_set_maxdbs(env, 16) != MDBX_SUCCESS)
      return false;
    if (mdbx_env_set_geometry(env, -1, -1, 64 << 20, -1, -1, -1) != MDBX_SUCCESS)
      return false;
    if (mdbx_env_open(env, db, MDBX_NOSUBDIR | MDBX_UTTERLY_NOSYNC, 0644) != MDBX_SUCCESS)
      return false;
    MDBX_stat st;
    if (mdbx_env_stat_ex(env, nullptr, &st, sizeof(st)) != MDBX_SUCCESS)
      return false;
    const size_t psize = st.ms_psize;
    maxkey_plain = size_t(mdbx_env_get_maxkeysize_ex(env, MDBX_DB_DEFAULTS));
    maxkey_dup = size_t(mdbx_env_get_maxkeysize_ex(env, MDBX_DUPSORT));
    // Tables. Values are sized from the page size so that the "multi" tables get several leaf pages.
    tabs.push_back(make_table("plain_small", false, 5, 4));
    tabs.push_back(make_table("plain_multi", false, 60, psize / 6));
    tabs.push_back(make_table("dup_small", true, 5, 4));
    tabs.push_back(make_table("dup_multi", true, 60, psize / 16));
    tabs.push_back(make_table("plain_one", false, 1, 4));
    tabs.push_back(make_table("dup_one", true, 1, 4));
    tabs.push_back(make_table("plain_empty", false, 0, 4));
    tabs.push_back(make_table("dup_empty", true, 0, 4));
    MDBX_txn *txn = nullptr;
    if (mdbx_txn_begin(env, nullptr, MDBX_TXN_READWRITE, &txn) != MDBX_SUCCESS)
      return false;
    bool ok = true;
    for (auto &t : tabs) {
      if (mdbx_dbi_open(txn, t.name, t.dup ? (MDBX_CREATE | MDBX_DUPSORT) : MDBX_CREATE, &t.dbi) != MDBX_SUCCESS)
        return false;
      fill(txn, t);
      MDBX_stat ds;
      if (mdbx_dbi_stat(txn, t.dbi, &ds, sizeof(ds)) != MDBX_SUCCESS)
        return false;
      t.depth = ds.ms_depth;
      if (t.n() > 5 && t.depth < 2)
        ok = false; // the tree must have more than one leaf page
    }
    if (mdbx_txn_commit(txn) != MDBX_SUCCESS)
      return false;
    printf("CM|env page_size=%zu maxkey_plain=%zu maxkey_dup=%zu setup_ok=%d\n", psize, maxkey_plain, maxkey_dup, ok);
    for (const auto &t : tabs)
      printf("CM|table %s dup=%d keys=%zu depth=%u\n", t.name, t.dup, t.n(), t.depth);
    return ok;
  }
};

struct ctx {
  MDBX_env *env = nullptr;
  size_t maxkey_plain = 0, maxkey_dup = 0;
  int setup_failures = 0;
  int scenarios = 0;
};

void print_start(setup_ctx &x, const table &t, const start &s) {
  MDBX_txn *txn = nullptr;
  if (mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn) != MDBX_SUCCESS)
    return;
  MDBX_cursor *c = nullptr;
  if (mdbx_cursor_open(txn, t.dbi, &c) == MDBX_SUCCESS) {
    const bool ok = s.run(txn, c, t);
    const probes p = probe(c);
    printf("CM|start tbl=%s depth=%u start=%s intended=%s setup_ok=%d state=%s %s\n", t.name, t.depth, s.name,
           s.intended, ok, classify(p, t.dup).c_str(), raw(p).c_str());
    mdbx_cursor_close(c);
  }
  mdbx_txn_abort(txn);
}

void run_scenario(setup_ctx &x, const table &t, const start &s, const opinfo &o, const call &k) {
  MDBX_txn *txn = nullptr;
  if (mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn) != MDBX_SUCCESS) {
    ++x.setup_failures;
    return;
  }
  MDBX_cursor *c = nullptr;
  bool ok = mdbx_cursor_open(txn, t.dbi, &c) == MDBX_SUCCESS;
  std::string s0 = "-";
  if (ok) {
    ok = s.run(txn, c, t);
    if (!ok) {
      ++x.setup_failures;
      printf("CM|SETUP-FAIL tbl=%s start=%s\n", t.name, s.name);
    }
    const probes p0 = probe(c);
    s0 = classify(p0, t.dup);
  }
  if (ok) {
    MDBX_val key = val_of(k.key), data = {nullptr, 0};
    std::string dstr = k.data;
    if (k.has_data)
      data = val_of(dstr);
    if (k.data_ptr0) {
      data.iov_base = nullptr;
      data.iov_len = 0;
    }
    MDBX_val *kp = k.key_null ? nullptr : &key;
    MDBX_val *dp = k.data_null ? nullptr : &data;
    // The start recipe may have deleted the searched key or value: reclassify such a "hit" as a miss.
    call kc = k;
    if (kc.c == cls::HIT || kc.c == cls::LASTHIT) {
      bool exists;
      if (t.dup && kc.has_data && !kc.data.empty()) {
        MDBX_cursor *tmp = nullptr;
        exists = mdbx_cursor_open(txn, t.dbi, &tmp) == MDBX_SUCCESS;
        if (exists) {
          MDBX_val k2 = val_of(kc.key), d2 = val_of(kc.data);
          exists = mdbx_cursor_get(tmp, &k2, &d2, MDBX_GET_BOTH) == MDBX_SUCCESS;
          mdbx_cursor_close(tmp);
        }
      } else {
        MDBX_val k2 = val_of(kc.key), d2 = {nullptr, 0};
        exists = mdbx_get(txn, t.dbi, &k2, &d2) == MDBX_SUCCESS;
      }
      if (!exists) {
        MDBX_val k2 = val_of(kc.key), d2 = {nullptr, 0};
        kc.c = mdbx_get_equal_or_great(txn, t.dbi, &k2, &d2) == MDBX_NOTFOUND ? cls::PAST : cls::GT;
      }
    } else if ((kc.c == cls::GT || kc.c == cls::PAST) && !(t.dup && kc.has_data)) {
      // the table may be too small for "a key between": decide GT or PAST from the data
      MDBX_val k2 = val_of(kc.key), d2 = {nullptr, 0};
      kc.c = mdbx_get_equal_or_great(txn, t.dbi, &k2, &d2) == MDBX_NOTFOUND ? cls::PAST : cls::GT;
    }
    const int rc = mdbx_cursor_get(c, kp, dp, o.op);
    std::string ret;
    if (rc == MDBX_SUCCESS || rc == MDBX_RESULT_TRUE) {
      ret = "{";
      if (kp)
        ret += show(*kp);
      ret += "/";
      if (dp)
        ret += show(*dp);
      ret += "}";
    }
    const probes p1 = probe(c);
    printf("CM|op=%s|tbl=%s|start=%s|intended=%s|start_state=%s|case=%s|rc=%s|ret=%s|%s|state=%s\n", o.name, t.name,
           s.name, s.intended, s0.c_str(), k.label.c_str(), rcname(rc).c_str(), ret.c_str(), raw(p1).c_str(),
           classify(p1, t.dup).c_str());
    ++x.scenarios;
  }
  if (c)
    mdbx_cursor_close(c);
  mdbx_txn_abort(txn);
}

} // namespace

// =============================================================================================
// 1. The full get-op matrix

TEST(ut_cursor_mechanics_measure, get_matrix) {
  const env_files_guard guard({kDb});
  if (MDBX_GTEST_IS_EXECUTION_TIMEOUT()) {
    GTEST_SKIP() << "SKIPPED by RUNTIME_LIMIT";
    return;
  }

  setup_ctx x;
  ASSERT_TRUE(x.open_env(kDb));

  // C-1: every call on an unbound cursor
  {
    MDBX_cursor *u = mdbx_cursor_create(nullptr);
    ASSERT_NE(u, nullptr);
    for (const auto &o : kOps) {
      MDBX_val k = val_of(x.tabs[0].keys[1]), d = {nullptr, 0};
      const int rc = mdbx_cursor_get(u, &k, &d, o.op);
      printf("CM|op=%s|tbl=unbound|start=U|rc=%s\n", o.name, rcname(rc).c_str());
    }
    mdbx_cursor_close(u);
  }

  for (const auto &t : x.tabs) {
    const size_t maxkey = t.dup ? x.maxkey_dup : x.maxkey_plain;
    for (const auto &s : kStarts) {
      if (s.for_dup_only && !t.dup)
        continue;
      if (s.for_nonempty_only && t.empty)
        continue;
      const bool one = t.n() == 1;
      if (s.one_only && !one)
        continue;
      if (one && !s.one_only && std::string(s.name) != "N" && std::string(s.name) != "Rlast")
        continue; // the single-record tables are only for N, R on the only record, and D0
      if (!one && !t.empty && s.one_only)
        continue;
      if (std::string(s.name) == "Rlast" && t.empty)
        continue;
      print_start(x, t, s);
      for (const auto &o : kOps) {
        if (o.dup_only && !t.dup)
          continue;
        for (const auto &k : make_calls(o, t, maxkey))
          run_scenario(x, t, s, o, k);
      }
    }
  }
  printf("CM|done phase=get scenarios=%d setup_failures=%d\n", x.scenarios, x.setup_failures);
  fflush(stdout);
  EXPECT_EQ(x.setup_failures, 0);
}

// =============================================================================================
// 2. put/del post-states

namespace {

void run_mutation(ctx &x, const table &t, const start &s, const char *act, MDBX_put_flags_t put_flags,
                  const std::string &key, const std::string &data, bool via_put) {
  MDBX_txn *txn = nullptr;
  if (mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn) != MDBX_SUCCESS) {
    ++x.setup_failures;
    return;
  }
  MDBX_cursor *c = nullptr;
  bool ok = mdbx_cursor_open(txn, t.dbi, &c) == MDBX_SUCCESS;
  if (ok) {
    ok = s.run(txn, c, t);
    if (!ok)
      ++x.setup_failures;
  }
  if (ok) {
    MDBX_val k = val_of(key), d = val_of(data);
    int rc;
    if (via_put)
      rc = mdbx_cursor_put(c, &k, &d, put_flags);
    else
      rc = mdbx_cursor_del(c, put_flags);
    MDBX_stat ds;
    std::string stat = "-";
    if (mdbx_dbi_stat(txn, t.dbi, &ds, sizeof(ds)) == MDBX_SUCCESS)
      stat = "items=" + std::to_string(ds.ms_entries) + " depth=" + std::to_string(ds.ms_depth);
    const probes p1 = probe(c);
    printf("CM|phase=mutation|tbl=%s|start=%s|act=%s|arg=%s/%s|rc=%s|%s|%s|stat=%s\n", t.name, s.name, act,
           key.substr(0, 10).c_str(), show(d).c_str(), rcname(rc).c_str(), raw(p1).c_str(), classify(p1, t.dup).c_str(),
           stat.c_str());
    ++x.scenarios;
  }
  if (c)
    mdbx_cursor_close(c);
  mdbx_txn_abort(txn);
}

} // namespace

TEST(ut_cursor_mechanics_measure, put_del) {
  const env_files_guard guard({kDb});
  if (MDBX_GTEST_IS_EXECUTION_TIMEOUT()) {
    GTEST_SKIP() << "SKIPPED by RUNTIME_LIMIT";
    return;
  }

  ctx x;
  ASSERT_EQ(mdbx_env_create(&x.env), MDBX_SUCCESS);
  env_handle_guard env_guard(&x.env);
  ASSERT_EQ(mdbx_env_set_maxdbs(x.env, 16), MDBX_SUCCESS);
  ASSERT_EQ(mdbx_env_set_geometry(x.env, -1, -1, 64 << 20, -1, -1, -1), MDBX_SUCCESS);
  ASSERT_EQ(mdbx_env_open(x.env, kDb, MDBX_NOSUBDIR | MDBX_UTTERLY_NOSYNC, 0644), MDBX_SUCCESS);

  MDBX_stat st;
  ASSERT_EQ(mdbx_env_stat_ex(x.env, nullptr, &st, sizeof(st)), MDBX_SUCCESS);
  const size_t psize = st.ms_psize;
  std::vector<table> tabs;
  tabs.push_back(make_table("plain_small", false, 5, 4));
  tabs.push_back(make_table("plain_multi", false, 60, psize / 6));
  tabs.push_back(make_table("dup_small", true, 5, 4));
  tabs.push_back(make_table("plain_empty", false, 0, 4));
  {
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    for (auto &t : tabs) {
      ASSERT_EQ(mdbx_dbi_open(txn, t.name, t.dup ? (MDBX_CREATE | MDBX_DUPSORT) : MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
      fill(txn, t);
      MDBX_stat ds;
      ASSERT_EQ(mdbx_dbi_stat(txn, t.dbi, &ds, sizeof(ds)), MDBX_SUCCESS);
      t.depth = ds.ms_depth;
    }
    ASSERT_EQ(mdbx_txn_commit(txn), MDBX_SUCCESS);
  }
  printf("CM|env page_size=%zu\n", psize);

  // put argument sets: a new key between, an existing key, the tail key, beyond the tail
  struct pvar {
    const char *name;
    MDBX_put_flags_t flags;
    int which; // 0 = new mid key, 1 = existing key, 2 = beyond-last key, 3 = new value under an existing dup key
    const char *data;
  };
  const pvar pvars[] = {
      {"upsert_new", MDBX_UPSERT, 0, "x"},
      {"upsert_same", MDBX_UPSERT, 1, nullptr}, // the existing data, resolved per table
      {"upsert_diff", MDBX_UPSERT, 1, "z"},
      {"noover_new", MDBX_NOOVERWRITE, 0, "x"},
      {"noover_existing", MDBX_NOOVERWRITE, 1, "z"},
      {"current_same", MDBX_CURRENT, 1, nullptr},
      {"current_diff", MDBX_CURRENT, 1, "zz"},
      {"append_tail", MDBX_APPEND, 2, "x"},
      {"append_nontail", MDBX_APPEND, 0, "x"},
  };
  const char *const put_start_list[] = {"N", "Rfirst", "Rmid", "Rlast", "E_afterNEXT", "Hmid", "Dmid"};

  for (const auto &t : tabs) {
    for (const char *sn : put_start_list) {
      const start *s = nullptr;
      for (const auto &cand : kStarts)
        if (std::string(cand.name) == sn) {
          s = &cand;
          break;
        }
      ASSERT_NE(s, nullptr);
      if (s->for_nonempty_only && t.empty)
        continue;
      if (std::string(sn) == "Dmid" && t.empty)
        continue;
      if (std::string(sn) == "E_afterNEXT" && (t.empty || t.n() < 2))
        continue;
      for (const auto &pv : pvars) {
        if (pv.which == 3 && !t.dup)
          continue;
        std::string key, data;
        if (t.empty) {
          key = make_key(30);
          data = pv.data ? pv.data : "x";
        } else {
          switch (pv.which) {
          case 0:
            key = mid_miss(t);
            break;
          case 1:
            key = t.keys[t.n() / 2];
            break;
          case 2:
            key = make_key(size_t(-1)); // replaced below with last+step
            {
              size_t v = 0;
              sscanf(t.keys[t.n() - 1].c_str() + 1, "%zu", &v);
              key = make_key(v + 10);
            }
            break;
          default:
            key = t.keys[1];
            break;
          }
          if (std::string(pv.name) == "upsert_same" || std::string(pv.name) == "current_same")
            data = t.dup ? t.value(t.n() / 2, 0) : t.value(t.n() / 2, 0);
          else
            data = pv.data;
        }
        run_mutation(x, t, *s, pv.name, pv.flags, key, data, true);
      }
      // del variants
      run_mutation(x, t, *s, "del_current", MDBX_CURRENT, t.empty ? make_key(30) : t.keys[t.n() / 2], "", false);
      if (t.dup)
        run_mutation(x, t, *s, "del_alldups", MDBX_ALLDUPS, t.keys[1], "", false);
      run_mutation(x, t, *s, "del_after_eof", MDBX_CURRENT, kHigh, "", false);
    }
  }
  printf("CM|done phase=put_del scenarios=%d setup_failures=%d\n", x.scenarios, x.setup_failures);
  fflush(stdout);
  EXPECT_EQ(x.setup_failures, 0);
}

// =============================================================================================
// 3. multi-cursor effects: mutations and structural events seen by other cursors

namespace {

struct mcs {
  MDBX_env *env = nullptr;
  MDBX_dbi dbi = 0;
  int scenarios = 0;

  ~mcs() {
    if (env)
      mdbx_env_close(env);
  }
};

std::string state_of(MDBX_cursor *c, bool dup) {
  const probes p = probe(c);
  return classify(p, dup) + " [" + raw(p) + "]";
}

void mc_print(const char *id, const char *tbl, const char *act, MDBX_cursor *b, MDBX_cursor *cc, bool dup,
              MDBX_txn *txn, MDBX_dbi d) {
  MDBX_stat ds;
  std::string stat = "-";
  if (mdbx_dbi_stat(txn, d, &ds, sizeof(ds)) == MDBX_SUCCESS)
    stat = "items=" + std::to_string(ds.ms_entries) + " depth=" + std::to_string(ds.ms_depth);
  printf("CM|phase=mc|id=%s|tbl=%s|act=%s|stat=%s|B=%s|C=%s\n", id, tbl, act, stat.c_str(), state_of(b, dup).c_str(),
         cc ? state_of(cc, dup).c_str() : "-");
  (void)txn;
}

bool mc_open_all(MDBX_txn *txn, MDBX_dbi dbi, MDBX_cursor **a, MDBX_cursor **b, MDBX_cursor **c) {
  if (mdbx_cursor_open(txn, dbi, a) != MDBX_SUCCESS)
    return false;
  if (mdbx_cursor_open(txn, dbi, b) != MDBX_SUCCESS)
    return false;
  if (c && mdbx_cursor_open(txn, dbi, c) != MDBX_SUCCESS)
    return false;
  return true;
}

} // namespace

TEST(ut_cursor_mechanics_measure, multicursor) {
  const env_files_guard guard({kDb});
  if (MDBX_GTEST_IS_EXECUTION_TIMEOUT()) {
    GTEST_SKIP() << "SKIPPED by RUNTIME_LIMIT";
    return;
  }

  mcs x;
  ASSERT_EQ(mdbx_env_create(&x.env), MDBX_SUCCESS);
  env_handle_guard env_guard(&x.env);
  ASSERT_EQ(mdbx_env_set_maxdbs(x.env, 16), MDBX_SUCCESS);
  ASSERT_EQ(mdbx_env_set_geometry(x.env, -1, -1, 64 << 20, -1, -1, -1), MDBX_SUCCESS);
  ASSERT_EQ(mdbx_env_open(x.env, kDb, MDBX_NOSUBDIR | MDBX_UTTERLY_NOSYNC, 0644), MDBX_SUCCESS);
  MDBX_stat st;
  ASSERT_EQ(mdbx_env_stat_ex(x.env, nullptr, &st, sizeof(st)), MDBX_SUCCESS);
  const size_t pad = st.ms_psize / 6;

  // ---------------------------------------------------------------- mc-1: leaf split seen by other cursors
  {
    table t = make_table("mc_plain_multi", false, 60, pad);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr, *c = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, &c));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[1])));
    ASSERT_TRUE(OK_(cget(c, MDBX_SET, t.keys[t.n() - 1])));
    mc_print("mc-1-before", t.name, "-", b, c, t.dup, txn, t.dbi);
    // insert enough mid keys to force at least one leaf split
    int inserted = 0;
    for (int i = 0; i < 40; ++i) {
      char buf[16];
      snprintf(buf, sizeof(buf), "n%04d~", 100 + i);
      const std::string ks(buf), dv(std::string(pad, 'x'));
      MDBX_val k = val_of(ks), d = val_of(dv);
      if (mdbx_cursor_put(a, &k, &d, MDBX_UPSERT) == MDBX_SUCCESS)
        ++inserted;
    }
    std::string act = "put_n0001..n0139_inserted=" + std::to_string(inserted);
    mc_print("mc-1-after", t.name, act.c_str(), b, c, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_cursor_close(c);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-2: root split seen by other cursors
  {
    table t = make_table("mc_dup_rootsplit", true, 40, pad);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE | MDBX_DUPSORT, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[0])));
    MDBX_stat before;
    ASSERT_EQ(mdbx_dbi_stat(txn, t.dbi, &before, sizeof(before)), MDBX_SUCCESS);
    mc_print("mc-2-before", t.name, "-", b, nullptr, t.dup, txn, t.dbi);
    for (int i = 0; i < 60; ++i) {
      char buf[16];
      snprintf(buf, sizeof(buf), "n%04d~", 100 + i);
      const std::string ks(buf), dv(std::string(pad, 'x'));
      MDBX_val k = val_of(ks), d = val_of(dv);
      mdbx_cursor_put(a, &k, &d, MDBX_UPSERT);
    }
    MDBX_stat after;
    ASSERT_EQ(mdbx_dbi_stat(txn, t.dbi, &after, sizeof(after)), MDBX_SUCCESS);
    std::string act = "put_x60 depth " + std::to_string(before.ms_depth) + "->" + std::to_string(after.ms_depth);
    mc_print("mc-2-after", t.name, act.c_str(), b, nullptr, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-3: merge/rebalance seen by other cursors
  {
    table t = make_table("mc_plain_merge", false, 60, pad);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[t.n() - 1])));
    mc_print("mc-3-before", t.name, "-", b, nullptr, t.dup, txn, t.dbi);
    for (size_t i = 0; i < 30; ++i) {
      MDBX_val k = val_of(t.keys[i]);
      ASSERT_EQ(mdbx_del(txn, t.dbi, &k, nullptr), MDBX_SUCCESS);
    }
    mc_print("mc-3-after", t.name, "del_k00010..k00300", b, nullptr, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-4: other cursor ON the deleted slot
  {
    table t = make_table("mc_del_same", false, 20, 4);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[5])));
    mc_print("mc-4-before", t.name, "-", b, nullptr, t.dup, txn, t.dbi);
    ASSERT_TRUE(OK_(cget(a, MDBX_SET, t.keys[5])));
    ASSERT_EQ(mdbx_cursor_del(a, MDBX_CURRENT), MDBX_SUCCESS);
    mc_print("mc-4-after", t.name, "del_same_slot", b, nullptr, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-5: other cursor right of the deleted slot
  {
    table t = make_table("mc_del_right", false, 20, 4);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[6])));
    ASSERT_TRUE(OK_(cget(a, MDBX_SET, t.keys[5])));
    ASSERT_EQ(mdbx_cursor_del(a, MDBX_CURRENT), MDBX_SUCCESS);
    mc_print("mc-5-after", t.name, "del_left_neighbor", b, nullptr, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-6: deleting the last record, B behind it
  {
    table t = make_table("mc_del_last", false, 20, 4);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[t.n() - 1])));
    ASSERT_TRUE(OK_(cget(a, MDBX_SET, t.keys[t.n() - 2])));
    ASSERT_EQ(mdbx_cursor_del(a, MDBX_CURRENT), MDBX_SUCCESS); // now b sits past the new tail
    mc_print("mc-6-after", t.name, "del_below_b", b, nullptr, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-7: emptying the tree under a positioned cursor
  {
    table t = make_table("mc_empty_tree", false, 10, 4);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[3])));
    ASSERT_TRUE(OK_(cmove(a, MDBX_FIRST)));
    for (size_t i = 0; i < t.n(); ++i)
      ASSERT_EQ(mdbx_cursor_del(a, MDBX_CURRENT), MDBX_SUCCESS);
    mc_print("mc-7-after", t.name, "del_all", b, nullptr, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-8: dup value deleted under a parked cursor
  {
    table t = make_table("mc_dup_valdel", true, 10, 4);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE | MDBX_DUPSORT, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[1]))); // keys[1] has three values
    ASSERT_TRUE(OK_(cmove(b, MDBX_NEXT_DUP)));      // parked on the second value
    ASSERT_TRUE(OK_(cget(a, MDBX_SET, t.keys[1]))); // a on the first value
    ASSERT_EQ(mdbx_cursor_del(a, MDBX_CURRENT), MDBX_SUCCESS);
    mc_print("mc-8-after", t.name, "del_first_value_under_b", b, nullptr, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-9: whole dupset deleted under a parked cursor
  {
    table t = make_table("mc_dup_alldups", true, 10, 4);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE | MDBX_DUPSORT, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[1])));
    ASSERT_TRUE(OK_(cmove(b, MDBX_NEXT_DUP)));
    ASSERT_TRUE(OK_(cget(a, MDBX_SET, t.keys[1])));
    ASSERT_EQ(mdbx_cursor_del(a, MDBX_ALLDUPS), MDBX_SUCCESS);
    mc_print("mc-9-after", t.name, "alldups_under_b", b, nullptr, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-10: append past a parked cursor at the tail
  {
    table t = make_table("mc_append_tail", false, 10, 4);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[t.n() - 1])));
    const std::string ks(make_key(99999)), dv("x");
    MDBX_val k = val_of(ks), d = val_of(dv);
    ASSERT_EQ(mdbx_cursor_put(a, &k, &d, MDBX_APPEND), MDBX_SUCCESS);
    mc_print("mc-10-after", t.name, "append_tail", b, nullptr, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-11: nested txn, commit keeps the child position
  {
    table t = make_table("mc_nested_commit", false, 10, 4);
    MDBX_txn *parent = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &parent), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(parent, t.name, MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
    fill(parent, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(parent, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[3])));
    MDBX_txn *child = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, parent, MDBX_TXN_READWRITE, &child), MDBX_SUCCESS);
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[3]))); // the cursor transparently works in the child
    const std::string dchild("child");
    MDBX_val k = val_of(t.keys[3]), d = val_of(dchild);
    ASSERT_EQ(mdbx_cursor_put(b, &k, &d, MDBX_CURRENT), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_txn_commit(child), MDBX_SUCCESS);
    mc_print("mc-11-after", t.name, "nested_commit_put_current", b, nullptr, t.dup, parent, t.dbi);
    mdbx_cursor_close(b);
    mdbx_txn_abort(parent);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-12: nested txn, abort restores the shadow
  {
    table t = make_table("mc_nested_abort", false, 10, 4);
    MDBX_txn *parent = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &parent), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(parent, t.name, MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
    fill(parent, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(parent, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[3])));
    MDBX_txn *child = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, parent, MDBX_TXN_READWRITE, &child), MDBX_SUCCESS);
    MDBX_val k = val_of(t.keys[3]);
    ASSERT_EQ(mdbx_del(child, t.dbi, &k, nullptr), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_txn_abort(child), MDBX_SUCCESS);
    mc_print("mc-12-after", t.name, "nested_abort_del", b, nullptr, t.dup, parent, t.dbi);
    mdbx_cursor_close(b);
    mdbx_txn_abort(parent);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-13: cursor survives the transaction end
  {
    table t = make_table("mc_keep", false, 10, 4);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[3])));
    ASSERT_EQ(mdbx_txn_commit(txn), MDBX_SUCCESS);
    mc_print("mc-13-after", t.name, "txn_commit_keep", b, nullptr, t.dup, txn, t.dbi);
    // renew into a fresh txn
    MDBX_txn *txn2 = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn2), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_cursor_renew(txn2, b), MDBX_SUCCESS);
    mc_print("mc-13-renewed", t.name, "renew", b, nullptr, t.dup, txn2, t.dbi);
    mdbx_cursor_close(b);
    mdbx_txn_abort(txn2);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-14: three cursors around a mid-table insert
  {
    table t = make_table("mc_three", false, 30, 4);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr, *c = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, &c));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[2])));
    ASSERT_TRUE(OK_(cget(c, MDBX_SET, t.keys[8])));
    ASSERT_TRUE(OK_(cget(a, MDBX_SET, t.keys[4])));
    const std::string kmid(mid_miss(t)), dv("x");
    MDBX_val k = val_of(kmid), d = val_of(dv);
    ASSERT_EQ(mdbx_cursor_put(a, &k, &d, MDBX_UPSERT), MDBX_SUCCESS);
    mc_print("mc-14-after", t.name, "put_mid_between_b_and_c", b, c, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_cursor_close(c);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  // ---------------------------------------------------------------- mc-15: delete_range under other cursors
  {
    table t = make_table("mc_delrange", true, 10, 4);
    MDBX_txn *txn = nullptr;
    ASSERT_EQ(mdbx_txn_begin(x.env, nullptr, MDBX_TXN_READWRITE, &txn), MDBX_SUCCESS);
    ASSERT_EQ(mdbx_dbi_open(txn, t.name, MDBX_CREATE | MDBX_DUPSORT, &t.dbi), MDBX_SUCCESS);
    fill(txn, t);
    MDBX_cursor *a = nullptr, *b = nullptr;
    ASSERT_TRUE(mc_open_all(txn, t.dbi, &a, &b, nullptr));
    ASSERT_TRUE(OK_(cget(b, MDBX_SET, t.keys[5])));
    ASSERT_TRUE(OK_(cmove(b, MDBX_NEXT_DUP)));
    ASSERT_TRUE(OK_(cget(a, MDBX_SET, t.keys[1])));
    ASSERT_TRUE(OK_(cmove(a, MDBX_NEXT_DUP))); // begin after the first value of keys[1]
    MDBX_cursor *rend = nullptr;
    ASSERT_TRUE(mdbx_cursor_open(txn, t.dbi, &rend) == MDBX_SUCCESS);
    ASSERT_TRUE(OK_(cget(rend, MDBX_SET, t.keys[7])));
    ASSERT_TRUE(OK_(cmove(rend, MDBX_LAST_DUP)));
    uint64_t affected = 0;
    ASSERT_EQ(mdbx_cursor_delete_range(a, rend, true, &affected), MDBX_SUCCESS);
    mc_print("mc-15-after", t.name, ("delete_range_covering_b affected=" + std::to_string(affected)).c_str(), b,
             nullptr, t.dup, txn, t.dbi);
    mdbx_cursor_close(a);
    mdbx_cursor_close(b);
    mdbx_cursor_close(rend);
    mdbx_txn_abort(txn);
    ++x.scenarios;
  }

  printf("CM|done phase=mc scenarios=%d\n", x.scenarios);
  fflush(stdout);
}
