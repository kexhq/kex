// kex_failures:main/0
function kex_failures_main$0() {
  {
    {
      const _ir_T$1 = new kex.Cons(4, new kex.Cons(6, kex.nil));
      let _ir_T$2;
      const outer_site_0$3 = kex.value_enter("failures.kex:17:26");
      const placed_0$4 = kex_failures_map_List__block0$5(_ir_T$1);
      _ir_T$2 = kex.value_leave(outer_site_0$3, placed_0$4);
      let _ir_T$6;
      const block$7 = (arg0$8) => {
        return kex.prelude_showValue(arg0$8);
      }
      _ir_T$6 = block$7;
      const _ir_T$9 = [_ir_T$6];
      let _ir_S$10;
      const outer_site_1$11 = kex.value_enter("failures.kex:17:15");
      const placed_1$12 = Kex_IO_printLine$13(_ir_T$2, _ir_T$9, kex.emptyMap);
      _ir_S$10 = kex.value_leave(outer_site_1$11, placed_1$12);
      const _ir_T$14 = new kex.Cons(4, new kex.Cons(6, kex.nil));
      let _ir_T$15;
      const outer_site_2$16 = kex.value_enter("failures.kex:18:26");
      const placed_2$17 = kex_failures_map_List__block1$18(_ir_T$14);
      _ir_T$15 = kex.value_leave(outer_site_2$16, placed_2$17);
      let _ir_T$19;
      const block$20 = (arg0$21) => {
        return kex.prelude_showValue(arg0$21);
      }
      _ir_T$19 = block$20;
      const _ir_T$22 = [_ir_T$19];
      let _ir_R$23;
      const outer_site_3$24 = kex.value_enter("failures.kex:18:15");
      const placed_3$25 = Kex_IO_printLine$13(_ir_T$15, _ir_T$22, kex.emptyMap);
      _ir_R$23 = kex.value_leave(outer_site_3$24, placed_3$25);
      const _ir_Sum$26 = kex.test_maybe_print_summary();
      return _ir_R$23;
    }
  }
}

// kex_failures:map/List__block0/1
function kex_failures_map_List__block0$0(p0) {
  {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.nil;
        }
        if (kex.isCons(a0)) {
          const _ir_T$1 = kex_failures_quarter$2(a0.head);
          const _ir_T$3 = kex_failures_map_List__block0$0(a0.tail);
          return new kex.Cons(_ir_T$1, _ir_T$3);
        }
        kex.noClause();
      }
    }
  }
}

// kex_failures:map/List__block1/1
function kex_failures_map_List__block1$0(p0) {
  {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.nil;
        }
        if (kex.isCons(a0)) {
          const _ir_T$1 = kex_failures_orZero$2(a0.head);
          const _ir_T$3 = kex_failures_map_List__block1$0(a0.tail);
          return new kex.Cons(_ir_T$1, _ir_T$3);
        }
        kex.noClause();
      }
    }
  }
}

// kex_failures:quarter/1
function kex_failures_quarter$0(p0) {
  {
    const a0 = p0;
    {
      const _ir_T$1 = kex_failures_half$2(a0);
      {
        if (kex.isTagged(_ir_T$1, "Error", 1)) {
          {
            if (_ir_T$1.fields[0] === kex.atom("None")) {
              return kex.atom("None");
            }
            return new kex.Tagged("Error", [_ir_T$1.fields[0]]);
          }
        }
        if (kex.isTagged(_ir_T$1, "Ok", 1)) {
          const first$3 = _ir_T$1.fields[0];
          return kex_failures_half$2(first$3);
        }
        return kex.fun_patternMismatch("failures.kex:5:26: ", _ir_T$1);
      }
    }
  }
}

// kex_failures:orZero/1
function kex_failures_orZero$0(p0) {
  {
    const a0 = p0;
    {
      const site$1 = kex.placeNow();
      try {
        const _ir_T$2 = kex_failures_quarter$3(a0);
        let result$4;
        chosen$5: {
          if (kex.isTagged(_ir_T$2, "Error", 1)) {
            throw new kex.TryFailure(_ir_T$2.fields[0]);
            break chosen$5;
          }
          if (kex.isTagged(_ir_T$2, "Ok", 1)) {
            result$4 = _ir_T$2.fields[0];
            break chosen$5;
          }
          result$4 = kex.fun_patternMismatch("failures.kex:10:30: ", _ir_T$2);
          break chosen$5;
        }
        return result$4;
      }
      catch (caught$6) {
        const error$7 = kex.rescued(caught$6, false, site$1);
        {
          return 0;
        }
      }
    }
  }
}

// kex_failures:half/1
function kex_failures_half$0(p0) {
  {
    const a0 = p0;
    {
      let t$1;
      const _ir_T$2 = kex.rem(a0, 2);
      t$1 = kex.equal(_ir_T$2, 0);
      {
        if (t$1 === true) {
          const _ir_T$3 = kex.div(a0, 2, "failures.kex:2:71: ");
          return new kex.Tagged("Ok", [_ir_T$3]);
        }
        if (t$1 === false) {
          return new kex.Tagged("Error", ["odd"]);
        }
        kex.noClause();
      }
    }
  }
}

