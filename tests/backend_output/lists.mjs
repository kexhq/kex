// kex_lists:main/0
function kex_lists_main$0() {
  {
    {
      const _ir_T$1 = new kex.Cons(1, new kex.Cons(2, new kex.Cons(3, kex.nil)));
      const _ir_T$2 = kex_lists_doubled$3(_ir_T$1);
      const _ir_T$4 = kex_lists_total$5(_ir_T$2, 0);
      let _ir_T$6;
      const block$7 = (arg0$8) => {
        return kex.prelude_showValue(arg0$8);
      }
      _ir_T$6 = block$7;
      const _ir_T$9 = [_ir_T$6];
      let _ir_S$10;
      const outer_site_0$11 = kex.value_enter("lists.kex:19:15");
      const placed_0$12 = Kex_IO_printLine$13(_ir_T$4, _ir_T$9, kex.emptyMap);
      _ir_S$10 = kex.value_leave(outer_site_0$11, placed_0$12);
      const _ir_T$14 = new kex.Cons(1, new kex.Cons(2, kex.nil));
      const _ir_T$15 = new kex.Cons(1, new kex.Cons(2, new kex.Cons(3, kex.nil)));
      const _ir_T$16 = new kex.Cons(_ir_T$14, new kex.Cons(_ir_T$15, kex.nil));
      let _ir_T$17;
      const outer_site_1$18 = kex.value_enter("lists.kex:20:39");
      const placed_1$19 = kex_lists_map_List__block0$20(_ir_T$16);
      _ir_T$17 = kex.value_leave(outer_site_1$18, placed_1$19);
      let _ir_T$21;
      const block$22 = (arg0$23) => {
        return kex.prelude_showValue(arg0$23);
      }
      _ir_T$21 = block$22;
      const _ir_T$24 = [_ir_T$21];
      let _ir_R$25;
      const outer_site_2$26 = kex.value_enter("lists.kex:20:15");
      const placed_2$27 = Kex_IO_printLine$13(_ir_T$17, _ir_T$24, kex.emptyMap);
      _ir_R$25 = kex.value_leave(outer_site_2$26, placed_2$27);
      const _ir_Sum$28 = kex.test_maybe_print_summary();
      return _ir_R$25;
    }
  }
}

// kex_lists:doubled/1
function kex_lists_doubled$0(p0) {
  {
    const a0 = p0;
    {
      {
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
    }
  }
}

// kex_lists:total/2
function kex_lists_total$0(p0, p1) {
  self: for (;;) {
    const a0 = p0;
    const a1 = p1;
    {
      {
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
  }
}

// kex_lists:map/List__block0/1
function kex_lists_map_List__block0$0(p0) {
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
            if (kex.isCons(a0.head) && kex.sameNumber(a0.head.head, 1) && kex.isCons(a0.head.tail) && kex.sameNumber(a0.head.tail.head, 2) && a0.head.tail.tail === kex.nil) {
              _ir_T$1 = 12;
              break chosen$2;
            }
            if (kex.isCons(a0.head) && kex.sameNumber(a0.head.head, 1) && kex.isCons(a0.head.tail) && kex.isCons(a0.head.tail.tail) && a0.head.tail.tail.tail === kex.nil) {
              _ir_T$1 = a0.head.tail.tail.head;
              break chosen$2;
            }
            _ir_T$1 = 0;
            break chosen$2;
          }
          const _ir_T$3 = kex_lists_map_List__block0$0(a0.tail);
          return new kex.Cons(_ir_T$1, _ir_T$3);
        }
        kex.noClause();
      }
    }
  }
}

