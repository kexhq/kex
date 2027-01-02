// kex_lists:main/0
function kex_lists_main$0() {
  const _ir_T$1 = new kex.Cons(1, new kex.Cons(2, new kex.Cons(3, kex.nil)));
  const _ir_T$2 = kex_lists_doubled$3(_ir_T$1);
  const _ir_T$4 = kex_lists_total$5(_ir_T$2, 0);
  const _ir_T$6 = (arg0$7) => {
    return kex.prelude_showValue(arg0$7);
  }
  const _ir_T$8 = [_ir_T$6];
  const outer_site_$9 = kex.value_enter("lists.kex:19:15");
  const placed_$10 = Kex_IO_printLine$11(_ir_T$4, _ir_T$8, kex.emptyMap);
  const _ir_S$12 = kex.value_leave(outer_site_$9, placed_$10);
  const _ir_T$13 = new kex.Cons(1, new kex.Cons(2, kex.nil));
  const _ir_T$14 = new kex.Cons(1, new kex.Cons(2, new kex.Cons(3, kex.nil)));
  const _ir_T$15 = new kex.Cons(_ir_T$13, new kex.Cons(_ir_T$14, kex.nil));
  const outer_site_$16 = kex.value_enter("lists.kex:20:39");
  const placed_$17 = kex_lists_map_List__block0$18(_ir_T$15);
  const _ir_T$19 = kex.value_leave(outer_site_$16, placed_$17);
  const _ir_T$20 = (arg0$21) => {
    return kex.prelude_showValue(arg0$21);
  }
  const _ir_T$22 = [_ir_T$20];
  const outer_site_$23 = kex.value_enter("lists.kex:20:15");
  const placed_$24 = Kex_IO_printLine$11(_ir_T$19, _ir_T$22, kex.emptyMap);
  const _ir_R$25 = kex.value_leave(outer_site_$23, placed_$24);
  const _ir_Sum$26 = kex.test_maybe_print_summary();
  return _ir_R$25;
}

// kex_lists:doubled into/2
function kex_lists_doubled_into$0(p0, p1) {
  self: for (;;) {
    const a0 = p0;
    const a1 = p1;
    if (a0 === kex.nil) {
      const list_rest$1 = kex.nil;
      return kex.list_fillRest(a1, list_rest$1);
    }
    if (kex.isCons(a0)) {
      const _ir_T$2 = kex.mul(a0.head, 2);
      const list_next$3 = new kex.Cons(_ir_T$2, kex.nil);
      kex.list_fillRest(a1, list_next$3);
      p0 = a0.tail;
      p1 = list_next$3;
      continue self;
    }
    kex.noClause();
  }
}

// kex_lists:total/2
function kex_lists_total$0(p0, p1) {
  self: for (;;) {
    const a0 = p0;
    const a1 = p1;
    if (a0 === kex.nil) {
      return a1;
    }
    if (kex.isCons(a0)) {
      const _ir_T$1 = kex.add(a1, a0.head);
      p0 = a0.tail;
      p1 = _ir_T$1;
      continue self;
    }
    kex.noClause();
  }
}

// kex_lists:map/List__block0 into/2
function kex_lists_map_List__block0_into$0(p0, p1) {
  self: for (;;) {
    const a0 = p0;
    const a1 = p1;
    if (a0 === kex.nil) {
      const list_rest$1 = kex.nil;
      return kex.list_fillRest(a1, list_rest$1);
    }
    if (kex.isCons(a0)) {
      let _ir_T$2;
      chosen$3: {
        if (kex.isCons(a0.head) && kex.sameNumber(a0.head.head, 1) && kex.isCons(a0.head.tail) && kex.sameNumber(a0.head.tail.head, 2) && a0.head.tail.tail === kex.nil) {
          _ir_T$2 = 12;
          break chosen$3;
        }
        if (kex.isCons(a0.head) && kex.sameNumber(a0.head.head, 1) && kex.isCons(a0.head.tail) && kex.isCons(a0.head.tail.tail) && a0.head.tail.tail.tail === kex.nil) {
          _ir_T$2 = a0.head.tail.tail.head;
          break chosen$3;
        }
        _ir_T$2 = 0;
      }
      const list_next$4 = new kex.Cons(_ir_T$2, kex.nil);
      kex.list_fillRest(a1, list_next$4);
      p0 = a0.tail;
      p1 = list_next$4;
      continue self;
    }
    kex.noClause();
  }
}

// kex_lists:doubled/1
function kex_lists_doubled$0(a0) {
  const list_last$1 = new kex.Cons(atom_None$2, kex.nil);
  kex_lists_doubled_into$3(a0, list_last$1);
  return kex.list_filledRest(list_last$1);
}

// kex_lists:map/List__block0/1
function kex_lists_map_List__block0$0(a0) {
  const list_last$1 = new kex.Cons(atom_None$2, kex.nil);
  kex_lists_map_List__block0_into$3(a0, list_last$1);
  return kex.list_filledRest(list_last$1);
}

