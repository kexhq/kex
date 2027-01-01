// kex_numbers:main/0
function kex_numbers_main$0() {
  {
    {
      const _ir_T$1 = new kex.Cons(3, new kex.Cons(4, kex.nil));
      let _ir_S$2;
      const outer_site_0$3 = kex.value_enter("numbers.kex:18:15");
      const placed_0$4 = kex_numbers_each_List__block0$5(_ir_T$1);
      _ir_S$2 = kex.value_leave(outer_site_0$3, placed_0$4);
      const t$6 = new kex.Float(1);
      const t$7 = new kex.Float(2);
      const _ir_T$8 = new kex.Cons(t$6, new kex.Cons(t$7, kex.nil));
      let _ir_S$9;
      const outer_site_1$10 = kex.value_enter("numbers.kex:19:19");
      const placed_1$11 = kex_numbers_each_List__block1$12(_ir_T$8);
      _ir_S$9 = kex.value_leave(outer_site_1$10, placed_1$11);
      const _ir_T$13 = new kex.Cons(5, new kex.Cons(11, kex.nil));
      let _ir_S$14;
      const outer_site_2$15 = kex.value_enter("numbers.kex:20:16");
      const placed_2$16 = kex_numbers_each_List__block2$17(_ir_T$13);
      _ir_S$14 = kex.value_leave(outer_site_2$15, placed_2$16);
      const _ir_T$18 = new kex.Cons(-3, new kex.Cons(0, new kex.Cons(3, kex.nil)));
      let _ir_T$19;
      const outer_site_3$20 = kex.value_enter("numbers.kex:21:30");
      const placed_3$21 = kex_numbers_map_List__block3$22(_ir_T$18);
      _ir_T$19 = kex.value_leave(outer_site_3$20, placed_3$21);
      let _ir_T$23;
      const block$24 = (arg0$25) => {
        return kex.prelude_showValue(arg0$25);
      }
      _ir_T$23 = block$24;
      const _ir_T$26 = [_ir_T$23];
      let _ir_R$27;
      const outer_site_4$28 = kex.value_enter("numbers.kex:21:15");
      const placed_4$29 = Kex_IO_printLine$30(_ir_T$19, _ir_T$26, kex.emptyMap);
      _ir_R$27 = kex.value_leave(outer_site_4$28, placed_4$29);
      const _ir_Sum$31 = kex.test_maybe_print_summary();
      return _ir_R$27;
    }
  }
}

// kex_numbers:each/List__block0/1
function kex_numbers_each_List__block0$0(p0) {
  self: for (;;) {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.atom("Kex.Unit");
        }
        if (kex.isCons(a0)) {
          const _ir_T_ir_B$1 = kex.add(a0.head, 1);
          const _ir_T_ir_B$2 = kex.mul(a0.head, _ir_T_ir_B$1);
          let _ir_T_ir_B$3;
          const block$4 = (arg0$5) => {
            return kex.prelude_showValue(arg0$5);
          }
          _ir_T_ir_B$3 = block$4;
          const _ir_T_ir_B$6 = [_ir_T_ir_B$3];
          let _ir_S$7;
          const outer_site_5$8 = kex.value_enter("numbers.kex:18:33");
          const placed_5$9 = Kex_IO_printLine$10(_ir_T_ir_B$2, _ir_T_ir_B$6, kex.emptyMap);
          _ir_S$7 = kex.value_leave(outer_site_5$8, placed_5$9);
          p0 = a0.tail;
          continue self;
        }
        kex.noClause();
      }
    }
  }
}

// kex_numbers:each/List__block1/1
function kex_numbers_each_List__block1$0(p0) {
  self: for (;;) {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.atom("Kex.Unit");
        }
        if (kex.isCons(a0)) {
          const t$1 = kex.floatValue(a0.head);
          const _ir_T_ir_B$2 = kex_numbers_halfway$3(t$1, 2.5);
          let _ir_T_ir_B$4;
          const block$5 = (arg0$6) => {
            return kex.prelude_showValue(arg0$6);
          }
          _ir_T_ir_B$4 = block$5;
          const _ir_T_ir_B$7 = [_ir_T_ir_B$4];
          let _ir_S$8;
          const outer_site_6$9 = kex.value_enter("numbers.kex:19:37");
          const t$10 = new kex.Float(_ir_T_ir_B$2);
          const placed_6$11 = Kex_IO_printLine$12(t$10, _ir_T_ir_B$7, kex.emptyMap);
          _ir_S$8 = kex.value_leave(outer_site_6$9, placed_6$11);
          p0 = a0.tail;
          continue self;
        }
        kex.noClause();
      }
    }
  }
}

// kex_numbers:each/List__block2/1
function kex_numbers_each_List__block2$0(p0) {
  self: for (;;) {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.atom("Kex.Unit");
        }
        if (kex.isCons(a0)) {
          let _ir_T_ir_B$1;
          const t$2 = kex.atLeast(a0.head, 1);
          chosen$3: {
            if (t$2 === true) {
              _ir_T_ir_B$1 = kex.less(a0.head, 10);
              break chosen$3;
            }
            if (t$2 === false) {
              _ir_T_ir_B$1 = false;
              break chosen$3;
            }
            kex.noClause();
          }
          let _ir_T_ir_B$4;
          const block$5 = (arg0$6) => {
            return kex.prelude_showValue(arg0$6);
          }
          _ir_T_ir_B$4 = block$5;
          const _ir_T_ir_B$7 = [_ir_T_ir_B$4];
          let _ir_S$8;
          const outer_site_7$9 = kex.value_enter("numbers.kex:20:34");
          const placed_7$10 = Kex_IO_printLine$11(_ir_T_ir_B$1, _ir_T_ir_B$7, kex.emptyMap);
          _ir_S$8 = kex.value_leave(outer_site_7$9, placed_7$10);
          p0 = a0.tail;
          continue self;
        }
        kex.noClause();
      }
    }
  }
}

// kex_numbers:map/List__block3/1
function kex_numbers_map_List__block3$0(p0) {
  {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.nil;
        }
        if (kex.isCons(a0)) {
          const _ir_T$1 = kex_numbers_sign$2(a0.head);
          const _ir_T$3 = kex_numbers_map_List__block3$0(a0.tail);
          return new kex.Cons(_ir_T$1, _ir_T$3);
        }
        kex.noClause();
      }
    }
  }
}

// kex_numbers:halfway/2
function kex_numbers_halfway$0(p0, p1) {
  {
    const a0 = p0;
    const a1 = p1;
    {
      const _ir_T$1 = kex.floatAdd(a0, a1, "numbers.kex:4:49: ");
      return kex.floatDivide(_ir_T$1, 2, "numbers.kex:4:54: ");
    }
  }
}

// kex_numbers:sign/1
function kex_numbers_sign$0(p0) {
  {
    const a0 = p0;
    {
      let _ir_S$1;
      const t$2 = kex.less(a0, 0);
      chosen$3: {
        if (t$2 === true) {
          let _ir_Unused$4;
          return -1;
          _ir_S$1 = kex.atom("Kex.Unit");
          break chosen$3;
        }
        if (t$2 === false) {
          const t$5 = kex.equal(a0, 0);
          chosen$6: {
            if (t$5 === true) {
              let _ir_Unused$7;
              return 0;
              _ir_S$1 = kex.atom("Kex.Unit");
              break chosen$6;
            }
            if (t$5 === false) {
              _ir_S$1 = kex.atom("Kex.Unit");
              break chosen$6;
            }
            kex.noClause();
          }
          break chosen$3;
        }
        kex.noClause();
      }
      return 1;
    }
  }
}

