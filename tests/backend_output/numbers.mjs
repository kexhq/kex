// kex_numbers:main/0
function kex_numbers_main$0() {
  const _ir_T$1 = new kex.Cons(3, new kex.Cons(4, kex.nil));
  const outer_site_$2 = kex.value_enter("numbers.kex:18:15");
  const placed_$3 = kex_numbers_each_List__block0$4(_ir_T$1);
  const _ir_S$5 = kex.value_leave(outer_site_$2, placed_$3);
  const t$6 = new kex.Float(1);
  const t$7 = new kex.Float(2);
  const _ir_T$8 = new kex.Cons(t$6, new kex.Cons(t$7, kex.nil));
  const outer_site_$9 = kex.value_enter("numbers.kex:19:19");
  const placed_$10 = kex_numbers_each_List__block1$11(_ir_T$8);
  const _ir_S$12 = kex.value_leave(outer_site_$9, placed_$10);
  const _ir_T$13 = new kex.Cons(5, new kex.Cons(11, kex.nil));
  const outer_site_$14 = kex.value_enter("numbers.kex:20:16");
  const placed_$15 = kex_numbers_each_List__block2$16(_ir_T$13);
  const _ir_S$17 = kex.value_leave(outer_site_$14, placed_$15);
  const _ir_T$18 = new kex.Cons(-3, new kex.Cons(0, new kex.Cons(3, kex.nil)));
  const outer_site_$19 = kex.value_enter("numbers.kex:21:30");
  const placed_$20 = kex_numbers_map_List__block3$21(_ir_T$18);
  const _ir_T$22 = kex.value_leave(outer_site_$19, placed_$20);
  const _ir_T$23 = (arg0$24) => {
    return kex.prelude_showValue(arg0$24);
  }
  const _ir_T$25 = [_ir_T$23];
  const outer_site_$26 = kex.value_enter("numbers.kex:21:15");
  const placed_$27 = Kex_IO_printLine$28(_ir_T$22, _ir_T$25, kex.emptyMap);
  const _ir_R$29 = kex.value_leave(outer_site_$26, placed_$27);
  const _ir_Sum$30 = kex.test_maybe_print_summary();
  return _ir_R$29;
}

// kex_numbers:each/List__block0/1
function kex_numbers_each_List__block0$0(p0) {
  self: for (;;) {
    const a0 = p0;
    if (a0 === kex.nil) {
      return atom_Kex_Unit$1;
    }
    if (kex.isCons(a0)) {
      const _ir_T_ir_B$2 = kex.add(a0.head, 1);
      const _ir_T_ir_B$3 = kex.mul(a0.head, _ir_T_ir_B$2);
      const _ir_T_ir_B$4 = (arg0$5) => {
        return kex.prelude_showValue(arg0$5);
      }
      const _ir_T_ir_B$6 = [_ir_T_ir_B$4];
      const outer_site_$7 = kex.value_enter("numbers.kex:18:33");
      const placed_$8 = Kex_IO_printLine$9(_ir_T_ir_B$3, _ir_T_ir_B$6, kex.emptyMap);
      const _ir_S$10 = kex.value_leave(outer_site_$7, placed_$8);
      p0 = a0.tail;
      continue self;
    }
    kex.noClause();
  }
}

// kex_numbers:each/List__block1/1
function kex_numbers_each_List__block1$0(p0) {
  self: for (;;) {
    const a0 = p0;
    if (a0 === kex.nil) {
      return atom_Kex_Unit$1;
    }
    if (kex.isCons(a0)) {
      const t$2 = kex.floatValue(a0.head);
      const _ir_T_ir_B$3 = kex_numbers_halfway$4(t$2, 2.5);
      const _ir_T_ir_B$5 = (arg0$6) => {
        return kex.prelude_showValue(arg0$6);
      }
      const _ir_T_ir_B$7 = [_ir_T_ir_B$5];
      const outer_site_$8 = kex.value_enter("numbers.kex:19:37");
      const t$9 = new kex.Float(_ir_T_ir_B$3);
      const placed_$10 = Kex_IO_printLine$11(t$9, _ir_T_ir_B$7, kex.emptyMap);
      const _ir_S$12 = kex.value_leave(outer_site_$8, placed_$10);
      p0 = a0.tail;
      continue self;
    }
    kex.noClause();
  }
}

// kex_numbers:each/List__block2/1
function kex_numbers_each_List__block2$0(p0) {
  self: for (;;) {
    const a0 = p0;
    if (a0 === kex.nil) {
      return atom_Kex_Unit$1;
    }
    if (kex.isCons(a0)) {
      let _ir_T_ir_B$2;
      const t$3 = kex.atLeast(a0.head, 1);
      chosen$4: {
        if (t$3 === true) {
          _ir_T_ir_B$2 = kex.less(a0.head, 10);
          break chosen$4;
        }
        if (t$3 === false) {
          _ir_T_ir_B$2 = false;
          break chosen$4;
        }
        kex.noClause();
      }
      const _ir_T_ir_B$5 = (arg0$6) => {
        return kex.prelude_showValue(arg0$6);
      }
      const _ir_T_ir_B$7 = [_ir_T_ir_B$5];
      const outer_site_$8 = kex.value_enter("numbers.kex:20:34");
      const placed_$9 = Kex_IO_printLine$10(_ir_T_ir_B$2, _ir_T_ir_B$7, kex.emptyMap);
      const _ir_S$11 = kex.value_leave(outer_site_$8, placed_$9);
      p0 = a0.tail;
      continue self;
    }
    kex.noClause();
  }
}

// kex_numbers:map/List__block3 into/2
function kex_numbers_map_List__block3_into$0(p0, p1) {
  self: for (;;) {
    const a0 = p0;
    const a1 = p1;
    if (a0 === kex.nil) {
      const list_rest$1 = kex.nil;
      return kex.list_fillRest(a1, list_rest$1);
    }
    if (kex.isCons(a0)) {
      const _ir_T$2 = kex_numbers_sign$3(a0.head);
      const list_next$4 = new kex.Cons(_ir_T$2, kex.nil);
      kex.list_fillRest(a1, list_next$4);
      p0 = a0.tail;
      p1 = list_next$4;
      continue self;
    }
    kex.noClause();
  }
}

// kex_numbers:halfway/2
function kex_numbers_halfway$0(a0, a1) {
  const _ir_T$1 = kex.floatAdd(a0, a1, "numbers.kex:4:49: ");
  return kex.floatDivide(_ir_T$1, 2, "numbers.kex:4:54: ");
}

// kex_numbers:sign/1
function kex_numbers_sign$0(a0) {
  let _ir_S$1;
  const t$2 = kex.less(a0, 0);
  chosen$3: {
    if (t$2 === true) {
      return -1;
    }
    if (t$2 === false) {
      const t$4 = kex.equal(a0, 0);
      chosen$5: {
        if (t$4 === true) {
          return 0;
        }
        if (t$4 === false) {
          _ir_S$1 = atom_Kex_Unit$6;
          break chosen$5;
        }
        kex.noClause();
      }
      break chosen$3;
    }
    kex.noClause();
  }
  return 1;
}

// kex_numbers:map/List__block3/1
function kex_numbers_map_List__block3$0(a0) {
  const list_last$1 = new kex.Cons(atom_None$2, kex.nil);
  kex_numbers_map_List__block3_into$3(a0, list_last$1);
  return kex.list_filledRest(list_last$1);
}

