// kex_failures:main/0
function kex_failures_main$0() {
  const _ir_T$1 = new kex.Cons(4, new kex.Cons(6, kex.nil));
  const outer_site_$2 = kex.value_enter("failures.kex:17:26");
  const placed_$3 = kex_failures_map_List__block0$4(_ir_T$1);
  const _ir_T$5 = kex.value_leave(outer_site_$2, placed_$3);
  const _ir_T$6 = (arg0$7) => {
    return kex.prelude_showValue(arg0$7);
  }
  const _ir_T$8 = [_ir_T$6];
  const outer_site_$9 = kex.value_enter("failures.kex:17:15");
  const placed_$10 = Kex_IO_printLine$11(_ir_T$5, _ir_T$8, kex.emptyMap);
  const _ir_S$12 = kex.value_leave(outer_site_$9, placed_$10);
  const _ir_T$13 = new kex.Cons(4, new kex.Cons(6, kex.nil));
  const outer_site_$14 = kex.value_enter("failures.kex:18:26");
  const placed_$15 = kex_failures_map_List__block1$16(_ir_T$13);
  const _ir_T$17 = kex.value_leave(outer_site_$14, placed_$15);
  const _ir_T$18 = (arg0$19) => {
    return kex.prelude_showValue(arg0$19);
  }
  const _ir_T$20 = [_ir_T$18];
  const outer_site_$21 = kex.value_enter("failures.kex:18:15");
  const placed_$22 = Kex_IO_printLine$11(_ir_T$17, _ir_T$20, kex.emptyMap);
  const _ir_R$23 = kex.value_leave(outer_site_$21, placed_$22);
  const _ir_Sum$24 = kex.test_maybe_print_summary();
  return _ir_R$23;
}

// kex_failures:map/List__block0 into/2
function kex_failures_map_List__block0_into$0(p0, p1) {
  self: for (;;) {
    const a0 = p0;
    const a1 = p1;
    if (a0 === kex.nil) {
      const list_rest$1 = kex.nil;
      return kex.list_fillRest(a1, list_rest$1);
    }
    if (kex.isCons(a0)) {
      const _ir_T$2 = kex_failures_quarter$3(a0.head);
      const list_next$4 = new kex.Cons(_ir_T$2, kex.nil);
      kex.list_fillRest(a1, list_next$4);
      p0 = a0.tail;
      p1 = list_next$4;
      continue self;
    }
    kex.noClause();
  }
}

// kex_failures:map/List__block1 into/2
function kex_failures_map_List__block1_into$0(p0, p1) {
  self: for (;;) {
    const a0 = p0;
    const a1 = p1;
    if (a0 === kex.nil) {
      const list_rest$1 = kex.nil;
      return kex.list_fillRest(a1, list_rest$1);
    }
    if (kex.isCons(a0)) {
      const _ir_T$2 = kex_failures_orZero$3(a0.head);
      const list_next$4 = new kex.Cons(_ir_T$2, kex.nil);
      kex.list_fillRest(a1, list_next$4);
      p0 = a0.tail;
      p1 = list_next$4;
      continue self;
    }
    kex.noClause();
  }
}

// kex_failures:quarter/1
function kex_failures_quarter$0(a0) {
  const _ir_T$1 = kex_failures_half$2(a0);
  if (kex.isTagged(_ir_T$1, "Error", 1)) {
    if (_ir_T$1.fields[0] === atom_None$3) {
      return atom_None$3;
    }
    return new kex.Tagged("Error", [_ir_T$1.fields[0]]);
  }
  if (kex.isTagged(_ir_T$1, "Ok", 1)) {
    const first$4 = _ir_T$1.fields[0];
    return kex_failures_half$2(first$4);
  }
  return kex.fun_patternMismatch("failures.kex:5:26: ", _ir_T$1);
}

// kex_failures:orZero/1
function kex_failures_orZero$0(a0) {
  const site$1 = kex.placeNow();
  try {
    const _ir_T$2 = kex_failures_quarter$3(a0);
    let result$4;
    chosen$5: {
      if (kex.isTagged(_ir_T$2, "Error", 1)) {
        throw new kex.TryFailure(_ir_T$2.fields[0]);
      }
      if (kex.isTagged(_ir_T$2, "Ok", 1)) {
        result$4 = _ir_T$2.fields[0];
        break chosen$5;
      }
      result$4 = kex.fun_patternMismatch("failures.kex:10:30: ", _ir_T$2);
    }
    return result$4;
  }
  catch (caught$6) {
    const error$7 = kex.rescued(caught$6, false, site$1);
    return 0;
  }
}

// kex_failures:half/1
function kex_failures_half$0(a0) {
  const _ir_T$1 = kex.rem(a0, 2);
  const t$2 = kex.equal(_ir_T$1, 0);
  if (t$2 === true) {
    const _ir_T$3 = kex.div(a0, 2, "failures.kex:2:71: ");
    return new kex.Tagged("Ok", [_ir_T$3]);
  }
  if (t$2 === false) {
    return new kex.Tagged("Error", ["odd"]);
  }
  kex.noClause();
}

// kex_failures:map/List__block0/1
function kex_failures_map_List__block0$0(a0) {
  const list_last$1 = new kex.Cons(atom_None$2, kex.nil);
  kex_failures_map_List__block0_into$3(a0, list_last$1);
  return kex.list_filledRest(list_last$1);
}

// kex_failures:map/List__block1/1
function kex_failures_map_List__block1$0(a0) {
  const list_last$1 = new kex.Cons(atom_None$2, kex.nil);
  kex_failures_map_List__block1_into$3(a0, list_last$1);
  return kex.list_filledRest(list_last$1);
}

