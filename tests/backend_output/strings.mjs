// kex_strings:main/0
function kex_strings_main$0() {
  const _ir_T$1 = new kex.Cons("Anna", new kex.Cons("Béla", kex.nil));
  const outer_site_$2 = kex.value_enter("strings.kex:11:26");
  const placed_$3 = kex_strings_each_List__block0$4(_ir_T$1);
  const _ir_S$5 = kex.value_leave(outer_site_$2, placed_$3);
  const _ir_T$6 = new kex.Cons("Anna", new kex.Cons("Béla", new kex.Cons("Cili", kex.nil)));
  const outer_site_$7 = kex.value_enter("strings.kex:12:45");
  const placed_$8 = kex_strings_map_List__block1$9(_ir_T$6);
  const _ir_T$10 = kex.value_leave(outer_site_$7, placed_$8);
  const _ir_T$11 = (arg0$12) => {
    return kex.prelude_showValue(arg0$12);
  }
  const _ir_T$13 = [_ir_T$11];
  const outer_site_$14 = kex.value_enter("strings.kex:12:15");
  const placed_$15 = Kex_IO_printLine$16(_ir_T$10, _ir_T$13, kex.emptyMap);
  const _ir_R$17 = kex.value_leave(outer_site_$14, placed_$15);
  const _ir_Sum$18 = kex.test_maybe_print_summary();
  return _ir_R$17;
}

// kex_strings:each/List__block0/1
function kex_strings_each_List__block0$0(p0) {
  self: for (;;) {
    const a0 = p0;
    if (a0 === kex.nil) {
      return atom_Kex_Unit$1;
    }
    if (kex.isCons(a0)) {
      const _ir_T_ir_B$2 = kex_strings_greeting$3(a0.head, 7);
      const _ir_T_ir_B$4 = (arg0$5) => {
        return kex.prelude_showValue(arg0$5);
      }
      const _ir_T_ir_B$6 = [_ir_T_ir_B$4];
      const outer_site_$7 = kex.value_enter("strings.kex:11:47");
      const placed_$8 = Kex_IO_printLine$9(_ir_T_ir_B$2, _ir_T_ir_B$6, kex.emptyMap);
      const _ir_S$10 = kex.value_leave(outer_site_$7, placed_$8);
      p0 = a0.tail;
      continue self;
    }
    kex.noClause();
  }
}

// kex_strings:map/List__block1/1
function kex_strings_map_List__block1$0(a0) {
  if (a0 === kex.nil) {
    return kex.nil;
  }
  if (kex.isCons(a0)) {
    let _ir_T$1;
    chosen$2: {
      if (a0.head === "Anna") {
        _ir_T$1 = true;
        break chosen$2;
      }
      if (a0.head === "Béla") {
        _ir_T$1 = true;
        break chosen$2;
      }
      _ir_T$1 = false;
    }
    const _ir_T$3 = kex_strings_map_List__block1$0(a0.tail);
    return new kex.Cons(_ir_T$1, _ir_T$3);
  }
  kex.noClause();
}

// kex_strings:greeting/2
function kex_strings_greeting$0(a0, a1) {
  const outer_site_$1 = kex.value_enter("strings.kex:2:54");
  const placed_$2 = kex.kex_show(a1);
  const _ir_T$3 = kex.value_leave(outer_site_$1, placed_$2);
  return kex.join("Szia, ", a0, "! (", _ir_T$3, ") ő");
}

