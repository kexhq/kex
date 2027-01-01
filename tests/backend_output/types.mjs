// kex_types:main/0
function kex_types_main$0() {
  {
    {
      const _ir_T$1 = new kex.Tagged("Circle", [2]);
      const _ir_T$2 = new kex.Tagged("Box", [2, 3]);
      const _ir_T$3 = new kex.Cons(kex.atom("Dot"), new kex.Cons(_ir_T$1, new kex.Cons(_ir_T$2, kex.nil)));
      let _ir_T$4;
      const outer_site_0$5 = kex.value_enter("types.kex:22:47");
      const placed_0$6 = kex_types_map_List__block0$7(_ir_T$3);
      _ir_T$4 = kex.value_leave(outer_site_0$5, placed_0$6);
      let _ir_T$8;
      const block$9 = (arg0$10) => {
        return kex.prelude_showValue(arg0$10);
      }
      _ir_T$8 = block$9;
      const _ir_T$11 = [_ir_T$8];
      let _ir_S$12;
      const outer_site_1$13 = kex.value_enter("types.kex:22:15");
      const placed_1$14 = Kex_IO_printLine$15(_ir_T$4, _ir_T$11, kex.emptyMap);
      _ir_S$12 = kex.value_leave(outer_site_1$13, placed_1$14);
      const _ir_T$16 = new kex.Tagged("Point", [1, 0]);
      const _ir_T$17 = new kex.Cons(_ir_T$16, kex.nil);
      let _ir_T$18;
      const outer_site_2$19 = kex.value_enter("types.kex:23:36");
      const placed_2$20 = kex_types_map_List__block1$21(_ir_T$17);
      _ir_T$18 = kex.value_leave(outer_site_2$19, placed_2$20);
      let _ir_T$22;
      const outer_site_3$23 = kex.value_enter("types.kex:23:48");
      const placed_3$24 = kex_types_map_List__block2$25(_ir_T$18);
      _ir_T$22 = kex.value_leave(outer_site_3$23, placed_3$24);
      let _ir_T$26;
      const block$27 = (arg0$28) => {
        return kex.prelude_showValue(arg0$28);
      }
      _ir_T$26 = block$27;
      const _ir_T$29 = [_ir_T$26];
      let _ir_R$30;
      const outer_site_4$31 = kex.value_enter("types.kex:23:15");
      const placed_4$32 = Kex_IO_printLine$15(_ir_T$22, _ir_T$29, kex.emptyMap);
      _ir_R$30 = kex.value_leave(outer_site_4$31, placed_4$32);
      const _ir_Sum$33 = kex.test_maybe_print_summary();
      return _ir_R$30;
    }
  }
}

// kex_types:map/List__block0/1
function kex_types_map_List__block0$0(p0) {
  {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.nil;
        }
        if (kex.isCons(a0)) {
          const _ir_T$1 = kex_types_area$2(a0.head);
          const _ir_T$3 = kex_types_map_List__block0$0(a0.tail);
          return new kex.Cons(_ir_T$1, _ir_T$3);
        }
        kex.noClause();
      }
    }
  }
}

// kex_types:map/List__block1/1
function kex_types_map_List__block1$0(p0) {
  {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.nil;
        }
        if (kex.isCons(a0)) {
          const _ir_T_ir_B$1 = kex.field(a0.head, 2);
          const _ir_T_ir_B$2 = kex.add(_ir_T_ir_B$1, 1);
          const _ir_field_ir_B$3 = kex.field(a0.head, 3);
          const _ir_T$4 = new kex.Tagged("Point", [_ir_T_ir_B$2, _ir_field_ir_B$3]);
          const _ir_T$5 = kex_types_map_List__block1$0(a0.tail);
          return new kex.Cons(_ir_T$4, _ir_T$5);
        }
        kex.noClause();
      }
    }
  }
}

// kex_types:map/List__block2/1
function kex_types_map_List__block2$0(p0) {
  {
    const a0 = p0;
    {
      {
        if (a0 === kex.nil) {
          return kex.nil;
        }
        if (kex.isCons(a0)) {
          const _ir_T_ir_B$1 = kex.field(a0.head, 2);
          const _ir_T_ir_B$2 = kex.field(a0.head, 3);
          const _ir_T$3 = kex.add(_ir_T_ir_B$1, _ir_T_ir_B$2);
          const _ir_T$4 = kex_types_map_List__block2$0(a0.tail);
          return new kex.Cons(_ir_T$3, _ir_T$4);
        }
        kex.noClause();
      }
    }
  }
}

// kex_types:area/1
function kex_types_area$0(p0) {
  {
    const a0 = p0;
    {
      {
        if (a0 === kex.atom("Dot")) {
          return 0;
        }
        if (kex.isTagged(a0, "Circle", 1)) {
          const _ir_T$1 = kex.mul(3, a0.fields[0]);
          return kex.mul(_ir_T$1, a0.fields[0]);
        }
        if (kex.isTagged(a0, "Box", 2)) {
          return kex.mul(a0.fields[0], a0.fields[1]);
        }
        kex.noClause();
      }
    }
  }
}

