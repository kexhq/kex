// kex_blocks:main/0
function kex_blocks_main$0() {
  {
    {
      const _ir_T$1 = new kex.Cons(1, new kex.Cons(2, kex.nil));
      let _ir_T$2;
      const outer_site_0$3 = kex.value_enter("blocks.kex:15:27");
      const placed_0$4 = kex_blocks_map_List__block0$5(_ir_T$1);
      _ir_T$2 = kex.value_leave(outer_site_0$3, placed_0$4);
      let _ir_T$6;
      const block$7 = (arg0$8) => {
        return kex.prelude_showValue(arg0$8);
      }
      _ir_T$6 = block$7;
      const _ir_T$9 = [_ir_T$6];
      let _ir_S$10;
      const outer_site_1$11 = kex.value_enter("blocks.kex:15:15");
      const placed_1$12 = Kex_IO_printLine$13(_ir_T$2, _ir_T$9, kex.emptyMap);
      _ir_S$10 = kex.value_leave(outer_site_1$11, placed_1$12);
      const _ir_T$14 = new kex.Cons(1, new kex.Cons(2, kex.nil));
      let _ir_T$15;
      const outer_site_2$16 = kex.value_enter("blocks.kex:16:26");
      const placed_2$17 = kex_blocks_map_List__block1$18(_ir_T$14);
      _ir_T$15 = kex.value_leave(outer_site_2$16, placed_2$17);
      let _ir_T$19;
      const outer_site_3$20 = kex.value_enter("blocks.kex:16:39");
      const placed_3$21 = kex_blocks_map_List__block2$22(_ir_T$15);
      _ir_T$19 = kex.value_leave(outer_site_3$20, placed_3$21);
      let _ir_T$23;
      const block$24 = (arg0$25) => {
        return kex.prelude_showValue(arg0$25);
      }
      _ir_T$23 = block$24;
      const _ir_T$26 = [_ir_T$23];
      let _ir_S$27;
      const outer_site_4$28 = kex.value_enter("blocks.kex:16:15");
      const placed_4$29 = Kex_IO_printLine$13(_ir_T$19, _ir_T$26, kex.emptyMap);
      _ir_S$27 = kex.value_leave(outer_site_4$28, placed_4$29);
      const _ir_T$30 = new kex.Cons(1, new kex.Cons(2, new kex.Cons(3, kex.nil)));
      const _ir_T$31 = kex_blocks_counted$32(_ir_T$30);
      let _ir_T$33;
      const block$34 = (arg0$35) => {
        return kex.prelude_showValue(arg0$35);
      }
      _ir_T$33 = block$34;
      const _ir_T$36 = [_ir_T$33];
      let _ir_R$37;
      const outer_site_5$38 = kex.value_enter("blocks.kex:17:15");
      const placed_5$39 = Kex_IO_printLine$13(_ir_T$31, _ir_T$36, kex.emptyMap);
      _ir_R$37 = kex.value_leave(outer_site_5$38, placed_5$39);
      const _ir_Sum$40 = kex.test_maybe_print_summary();
      return _ir_R$37;
    }
  }
}

// kex_blocks:map/List__block0/1
function kex_blocks_map_List__block0$0(p0) {
  {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.nil;
        }
        if (kex.isCons(a0)) {
          const _ir_T_ir_B$1 = kex.add(a0.head, 5);
          const _ir_T$2 = kex.add(_ir_T_ir_B$1, 5);
          const _ir_T$3 = kex_blocks_map_List__block0$0(a0.tail);
          return new kex.Cons(_ir_T$2, _ir_T$3);
        }
        kex.noClause();
      }
    }
  }
}

// kex_blocks:map/List__block1/1
function kex_blocks_map_List__block1$0(p0) {
  {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.nil;
        }
        if (kex.isCons(a0)) {
          let _ir_T$1;
          const block$2 = (n_i44_ir_B$3) => {
            return kex.add(n_i44_ir_B$3, a0.head);
          }
          _ir_T$1 = block$2;
          const _ir_T$4 = kex_blocks_map_List__block1$0(a0.tail);
          return new kex.Cons(_ir_T$1, _ir_T$4);
        }
        kex.noClause();
      }
    }
  }
}

// kex_blocks:map/List__block2/1
function kex_blocks_map_List__block2$0(p0) {
  {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.nil;
        }
        if (kex.isCons(a0)) {
          const _ir_T$1 = kex_blocks_twice$2(1, a0.head);
          const _ir_T$3 = kex_blocks_map_List__block2$0(a0.tail);
          return new kex.Cons(_ir_T$1, _ir_T$3);
        }
        kex.noClause();
      }
    }
  }
}

// kex_blocks:counted/1
function kex_blocks_counted$0(p0) {
  {
    const a0 = p0;
    {
      let _ir_T$1;
      const block$2 = (n$3, _ir_BlockState$4) => {
        const _ir_count$5 = kex.add(_ir_BlockState$4, n$3);
        return [_ir_count$5, _ir_count$5];
      }
      _ir_T$1 = block$2;
      let _ir_T$6;
      const block$7 = (_ir_Block$8) => {
        const outer_site_6$9 = kex.value_enter("blocks.kex:8:16");
        const placed_6$10 = kex_prelude_each_List$11(a0, _ir_Block$8);
        return kex.value_leave(outer_site_6$9, placed_6$10);
      }
      _ir_T$6 = block$7;
      const t$12 = kex.fun_threadState(_ir_T$1, 0, _ir_T$6);
      {
        if (kex.isTuple(t$12, 2)) {
          return t$12[1];
        }
        return kex.fun_patternMismatch("blocks.kex:11:10: ", t$12);
      }
    }
  }
}

// kex_blocks:twice/2
function kex_blocks_twice$0(p0, p1) {
  {
    const a0 = p0;
    const a1 = p1;
    {
      const _ir_T$1 = kex.apply(a1, a0);
      return kex.apply(a1, _ir_T$1);
    }
  }
}

