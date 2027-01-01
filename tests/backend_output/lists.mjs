// kex_lists:main/0
function kex_lists_main$0() {
  const _ir_T$1 = new kex.Cons(1, new kex.Cons(2, new kex.Cons(3, kex.nil)));
  const _ir_T$2 = kex_lists_doubled$3(_ir_T$1);
  const _ir_T$4 = kex_lists_total$5(_ir_T$2, 0);
  const _ir_T$6 = (arg0$7) => {
    return kex.prelude_showValue(arg0$7);
  }
  const _ir_T$8 = [_ir_T$6];
  const outer_site_0$9 = kex.value_enter("lists.kex:19:15");
  const placed_0$10 = Kex_IO_printLine$11(_ir_T$4, _ir_T$8, kex.emptyMap);
  const _ir_S$12 = kex.value_leave(outer_site_0$9, placed_0$10);
  const _ir_T$13 = new kex.Cons(1, new kex.Cons(2, kex.nil));
  const _ir_T$14 = new kex.Cons(1, new kex.Cons(2, new kex.Cons(3, kex.nil)));
  const _ir_T$15 = new kex.Cons(_ir_T$13, new kex.Cons(_ir_T$14, kex.nil));
  const outer_site_1$16 = kex.value_enter("lists.kex:20:39");
  const placed_1$17 = kex_lists_map_List__block0$18(_ir_T$15);
  const _ir_T$19 = kex.value_leave(outer_site_1$16, placed_1$17);
  const _ir_T$20 = (arg0$21) => {
    return kex.prelude_showValue(arg0$21);
  }
  const _ir_T$22 = [_ir_T$20];
  const outer_site_2$23 = kex.value_enter("lists.kex:20:15");
  const placed_2$24 = Kex_IO_printLine$11(_ir_T$19, _ir_T$22, kex.emptyMap);
  const _ir_R$25 = kex.value_leave(outer_site_2$23, placed_2$24);
  const _ir_Sum$26 = kex.test_maybe_print_summary();
  return _ir_R$25;
}

// kex_lists:doubled/1
function kex_lists_doubled$0(a0) {
  if (a0 === kex.nil) {
    return kex.nil;
  }
  if (kex.isCons(a0)) {
    const _ir_T$1 = kex.mul(a0.head, 2);
    const _ir_T$2 = kex_lists_doubled$0(a0.tail);
    return new kex.Cons(_ir_T$1, _ir_T$2);
  }
  kex.noClause();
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

// kex_lists:map/List__block0/1
function kex_lists_map_List__block0$0(a0) {
  if (a0 === kex.nil) {
    return kex.nil;
  }
  if (kex.isCons(a0)) {
    let _ir_T$1;
    chosen$2: {
      if (kex.isCons(a0.head) && kex.sameNumber(a0.head.head, 1) && kex.isCons(a0.head.tail) && kex.sameNumber(a0.head.tail.head, 2) && a0.head.tail.tail === kex.nil) {
        _ir_T$1 = 12;
        break chosen$2;
      }
      if (kex.isCons(a0.head) && kex.sameNumber(a0.head.head, 1) && kex.isCons(a0.head.tail) && kex.isCons(a0.head.tail.tail) && a0.head.tail.tail.tail === kex.nil) {
        _ir_T$1 = a0.head.tail.tail.head;
        break chosen$2;
      }
      _ir_T$1 = 0;
    }
    const _ir_T$3 = kex_lists_map_List__block0$0(a0.tail);
    return new kex.Cons(_ir_T$1, _ir_T$3);
  }
  kex.noClause();
}

