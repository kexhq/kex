// kex_types:main/0
function kex_types_main$0() {
  const _ir_T$1 = new kex.Tagged("Circle", [2]);
  const _ir_T$2 = new kex.Tagged("Box", [2, 3]);
  const _ir_T$3 = new kex.Cons(atom_Dot$4, new kex.Cons(_ir_T$1, new kex.Cons(_ir_T$2, kex.nil)));
  const outer_site_$5 = kex.value_enter("types.kex:22:47");
  const placed_$6 = kex_types_map_List__block0$7(_ir_T$3);
  const _ir_T$8 = kex.value_leave(outer_site_$5, placed_$6);
  const _ir_T$9 = (arg0$10) => {
    return kex.prelude_showValue(arg0$10);
  }
  const _ir_T$11 = [_ir_T$9];
  const outer_site_$12 = kex.value_enter("types.kex:22:15");
  const placed_$13 = Kex_IO_printLine$14(_ir_T$8, _ir_T$11, kex.emptyMap);
  const _ir_S$15 = kex.value_leave(outer_site_$12, placed_$13);
  const _ir_T$16 = new kex.Tagged("Point", [1, 0]);
  const _ir_T$17 = new kex.Cons(_ir_T$16, kex.nil);
  const outer_site_$18 = kex.value_enter("types.kex:23:36");
  const placed_$19 = kex_types_map_List__block1$20(_ir_T$17);
  const _ir_T$21 = kex.value_leave(outer_site_$18, placed_$19);
  const outer_site_$22 = kex.value_enter("types.kex:23:48");
  const placed_$23 = kex_types_map_List__block2$24(_ir_T$21);
  const _ir_T$25 = kex.value_leave(outer_site_$22, placed_$23);
  const _ir_T$26 = (arg0$27) => {
    return kex.prelude_showValue(arg0$27);
  }
  const _ir_T$28 = [_ir_T$26];
  const outer_site_$29 = kex.value_enter("types.kex:23:15");
  const placed_$30 = Kex_IO_printLine$14(_ir_T$25, _ir_T$28, kex.emptyMap);
  const _ir_R$31 = kex.value_leave(outer_site_$29, placed_$30);
  const _ir_Sum$32 = kex.test_maybe_print_summary();
  return _ir_R$31;
}

// kex_types:map/List__block0 into/2
function kex_types_map_List__block0_into$0(p0, p1) {
  self: for (;;) {
    const a0 = p0;
    const a1 = p1;
    if (a0 === kex.nil) {
      const list_rest$1 = kex.nil;
      return kex.list_fillRest(a1, list_rest$1);
    }
    if (kex.isCons(a0)) {
      const _ir_T$2 = kex_types_area$3(a0.head);
      const list_next$4 = new kex.Cons(_ir_T$2, kex.nil);
      kex.list_fillRest(a1, list_next$4);
      p0 = a0.tail;
      p1 = list_next$4;
      continue self;
    }
    kex.noClause();
  }
}

// kex_types:map/List__block1 into/2
function kex_types_map_List__block1_into$0(p0, p1) {
  self: for (;;) {
    const a0 = p0;
    const a1 = p1;
    if (a0 === kex.nil) {
      const list_rest$1 = kex.nil;
      return kex.list_fillRest(a1, list_rest$1);
    }
    if (kex.isCons(a0)) {
      const _ir_T_ir_B$2 = kex.field(a0.head, 2);
      const _ir_T_ir_B$3 = kex.add(_ir_T_ir_B$2, 1);
      const _ir_field_ir_B$4 = kex.field(a0.head, 3);
      const _ir_T$5 = new kex.Tagged("Point", [_ir_T_ir_B$3, _ir_field_ir_B$4]);
      const list_next$6 = new kex.Cons(_ir_T$5, kex.nil);
      kex.list_fillRest(a1, list_next$6);
      p0 = a0.tail;
      p1 = list_next$6;
      continue self;
    }
    kex.noClause();
  }
}

// kex_types:map/List__block2 into/2
function kex_types_map_List__block2_into$0(p0, p1) {
  self: for (;;) {
    const a0 = p0;
    const a1 = p1;
    if (a0 === kex.nil) {
      const list_rest$1 = kex.nil;
      return kex.list_fillRest(a1, list_rest$1);
    }
    if (kex.isCons(a0)) {
      const _ir_T_ir_B$2 = kex.field(a0.head, 2);
      const _ir_T_ir_B$3 = kex.field(a0.head, 3);
      const _ir_T$4 = kex.add(_ir_T_ir_B$2, _ir_T_ir_B$3);
      const list_next$5 = new kex.Cons(_ir_T$4, kex.nil);
      kex.list_fillRest(a1, list_next$5);
      p0 = a0.tail;
      p1 = list_next$5;
      continue self;
    }
    kex.noClause();
  }
}

// kex_types:area/1
function kex_types_area$0(a0) {
  if (a0 === atom_Dot$1) {
    return 0;
  }
  if (kex.isTagged(a0, "Circle", 1)) {
    const _ir_T$2 = kex.mul(3, a0.fields[0]);
    return kex.mul(_ir_T$2, a0.fields[0]);
  }
  if (kex.isTagged(a0, "Box", 2)) {
    return kex.mul(a0.fields[0], a0.fields[1]);
  }
  kex.noClause();
}

// kex_types:map/List__block0/1
function kex_types_map_List__block0$0(a0) {
  const list_last$1 = new kex.Cons(atom_None$2, kex.nil);
  kex_types_map_List__block0_into$3(a0, list_last$1);
  return kex.list_filledRest(list_last$1);
}

// kex_types:map/List__block1/1
function kex_types_map_List__block1$0(a0) {
  const list_last$1 = new kex.Cons(atom_None$2, kex.nil);
  kex_types_map_List__block1_into$3(a0, list_last$1);
  return kex.list_filledRest(list_last$1);
}

// kex_types:map/List__block2/1
function kex_types_map_List__block2$0(a0) {
  const list_last$1 = new kex.Cons(atom_None$2, kex.nil);
  kex_types_map_List__block2_into$3(a0, list_last$1);
  return kex.list_filledRest(list_last$1);
}

