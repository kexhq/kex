// kex_types:main/0
function kex_types_main$0() {
  const _ir_T$1 = new kex.Tagged("Circle", [2]);
  const _ir_T$2 = new kex.Tagged("Box", [2, 3]);
  const _ir_T$3 = new kex.Cons(kex.atom("Dot"), new kex.Cons(_ir_T$1, new kex.Cons(_ir_T$2, kex.nil)));
  const outer_site_0$4 = kex.value_enter("types.kex:22:47");
  const placed_0$5 = kex_types_map_List__block0$6(_ir_T$3);
  const _ir_T$7 = kex.value_leave(outer_site_0$4, placed_0$5);
  const _ir_T$8 = (arg0$9) => {
    return kex.prelude_showValue(arg0$9);
  }
  const _ir_T$10 = [_ir_T$8];
  const outer_site_1$11 = kex.value_enter("types.kex:22:15");
  const placed_1$12 = Kex_IO_printLine$13(_ir_T$7, _ir_T$10, kex.emptyMap);
  const _ir_S$14 = kex.value_leave(outer_site_1$11, placed_1$12);
  const _ir_T$15 = new kex.Tagged("Point", [1, 0]);
  const _ir_T$16 = new kex.Cons(_ir_T$15, kex.nil);
  const outer_site_2$17 = kex.value_enter("types.kex:23:36");
  const placed_2$18 = kex_types_map_List__block1$19(_ir_T$16);
  const _ir_T$20 = kex.value_leave(outer_site_2$17, placed_2$18);
  const outer_site_3$21 = kex.value_enter("types.kex:23:48");
  const placed_3$22 = kex_types_map_List__block2$23(_ir_T$20);
  const _ir_T$24 = kex.value_leave(outer_site_3$21, placed_3$22);
  const _ir_T$25 = (arg0$26) => {
    return kex.prelude_showValue(arg0$26);
  }
  const _ir_T$27 = [_ir_T$25];
  const outer_site_4$28 = kex.value_enter("types.kex:23:15");
  const placed_4$29 = Kex_IO_printLine$13(_ir_T$24, _ir_T$27, kex.emptyMap);
  const _ir_R$30 = kex.value_leave(outer_site_4$28, placed_4$29);
  const _ir_Sum$31 = kex.test_maybe_print_summary();
  return _ir_R$30;
}

// kex_types:map/List__block0/1
function kex_types_map_List__block0$0(a0) {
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

// kex_types:map/List__block1/1
function kex_types_map_List__block1$0(a0) {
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

// kex_types:map/List__block2/1
function kex_types_map_List__block2$0(a0) {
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

// kex_types:area/1
function kex_types_area$0(a0) {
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

