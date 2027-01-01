// kex_strings:main/0
function kex_strings_main$0() {
  {
    {
      const _ir_T$1 = new kex.Cons("Anna", new kex.Cons("Béla", kex.nil));
      let _ir_S$2;
      const outer_site_0$3 = kex.value_enter("strings.kex:11:26");
      const placed_0$4 = kex_strings_each_List__block0$5(_ir_T$1);
      _ir_S$2 = kex.value_leave(outer_site_0$3, placed_0$4);
      const _ir_T$6 = new kex.Cons("Anna", new kex.Cons("Béla", new kex.Cons("Cili", kex.nil)));
      let _ir_T$7;
      const outer_site_1$8 = kex.value_enter("strings.kex:12:45");
      const placed_1$9 = kex_strings_map_List__block1$10(_ir_T$6);
      _ir_T$7 = kex.value_leave(outer_site_1$8, placed_1$9);
      let _ir_T$11;
      const block$12 = (arg0$13) => {
        return kex.prelude_showValue(arg0$13);
      }
      _ir_T$11 = block$12;
      const _ir_T$14 = [_ir_T$11];
      let _ir_R$15;
      const outer_site_2$16 = kex.value_enter("strings.kex:12:15");
      const placed_2$17 = Kex_IO_printLine$18(_ir_T$7, _ir_T$14, kex.emptyMap);
      _ir_R$15 = kex.value_leave(outer_site_2$16, placed_2$17);
      const _ir_Sum$19 = kex.test_maybe_print_summary();
      return _ir_R$15;
    }
  }
}

// kex_strings:each/List__block0/1
function kex_strings_each_List__block0$0(p0) {
  self: for (;;) {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.atom("Kex.Unit");
        }
        if (kex.isCons(a0)) {
          const _ir_T_ir_B$1 = kex_strings_greeting$2(a0.head, 7);
          let _ir_T_ir_B$3;
          const block$4 = (arg0$5) => {
            return kex.prelude_showValue(arg0$5);
          }
          _ir_T_ir_B$3 = block$4;
          const _ir_T_ir_B$6 = [_ir_T_ir_B$3];
          let _ir_S$7;
          const outer_site_3$8 = kex.value_enter("strings.kex:11:47");
          const placed_3$9 = Kex_IO_printLine$10(_ir_T_ir_B$1, _ir_T_ir_B$6, kex.emptyMap);
          _ir_S$7 = kex.value_leave(outer_site_3$8, placed_3$9);
          p0 = a0.tail;
          continue self;
        }
        kex.noClause();
      }
    }
  }
}

// kex_strings:map/List__block1/1
function kex_strings_map_List__block1$0(p0) {
  {
    const a0 = p0;
    {
      {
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
            break chosen$2;
          }
          const _ir_T$3 = kex_strings_map_List__block1$0(a0.tail);
          return new kex.Cons(_ir_T$1, _ir_T$3);
        }
        kex.noClause();
      }
    }
  }
}

// kex_strings:greeting/2
function kex_strings_greeting$0(p0, p1) {
  {
    const a0 = p0;
    const a1 = p1;
    {
      let _ir_T$1;
      const outer_site_4$2 = kex.value_enter("strings.kex:2:54");
      const placed_4$3 = kex.kex_show(a1);
      _ir_T$1 = kex.value_leave(outer_site_4$2, placed_4$3);
      return kex.join("Szia, ", a0, "! (", _ir_T$1, ") ő");
    }
  }
}

