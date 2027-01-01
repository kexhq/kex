// kex_blocks:main/0
function kex_blocks_main$0() {
  const _ir_T$1 = new kex.Cons(1, new kex.Cons(2, kex.nil));
  const outer_site_0$2 = kex.value_enter("blocks.kex:15:27");
  const placed_0$3 = kex_blocks_map_List__block0$4(_ir_T$1);
  const _ir_T$5 = kex.value_leave(outer_site_0$2, placed_0$3);
  const _ir_T$6 = (arg0$7) => {
    return kex.prelude_showValue(arg0$7);
  }
  const _ir_T$8 = [_ir_T$6];
  const outer_site_1$9 = kex.value_enter("blocks.kex:15:15");
  const placed_1$10 = Kex_IO_printLine$11(_ir_T$5, _ir_T$8, kex.emptyMap);
  const _ir_S$12 = kex.value_leave(outer_site_1$9, placed_1$10);
  const _ir_T$13 = new kex.Cons(1, new kex.Cons(2, kex.nil));
  const outer_site_2$14 = kex.value_enter("blocks.kex:16:26");
  const placed_2$15 = kex_blocks_map_List__block1$16(_ir_T$13);
  const _ir_T$17 = kex.value_leave(outer_site_2$14, placed_2$15);
  const outer_site_3$18 = kex.value_enter("blocks.kex:16:39");
  const placed_3$19 = kex_blocks_map_List__block2$20(_ir_T$17);
  const _ir_T$21 = kex.value_leave(outer_site_3$18, placed_3$19);
  const _ir_T$22 = (arg0$23) => {
    return kex.prelude_showValue(arg0$23);
  }
  const _ir_T$24 = [_ir_T$22];
  const outer_site_4$25 = kex.value_enter("blocks.kex:16:15");
  const placed_4$26 = Kex_IO_printLine$11(_ir_T$21, _ir_T$24, kex.emptyMap);
  const _ir_S$27 = kex.value_leave(outer_site_4$25, placed_4$26);
  const _ir_T$28 = new kex.Cons(1, new kex.Cons(2, new kex.Cons(3, kex.nil)));
  const _ir_T$29 = kex_blocks_counted$30(_ir_T$28);
  const _ir_T$31 = (arg0$32) => {
    return kex.prelude_showValue(arg0$32);
  }
  const _ir_T$33 = [_ir_T$31];
  const outer_site_5$34 = kex.value_enter("blocks.kex:17:15");
  const placed_5$35 = Kex_IO_printLine$11(_ir_T$29, _ir_T$33, kex.emptyMap);
  const _ir_R$36 = kex.value_leave(outer_site_5$34, placed_5$35);
  const _ir_Sum$37 = kex.test_maybe_print_summary();
  return _ir_R$36;
}

// kex_blocks:map/List__block0/1
function kex_blocks_map_List__block0$0(a0) {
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

// kex_blocks:map/List__block1/1
function kex_blocks_map_List__block1$0(a0) {
  if (a0 === kex.nil) {
    return kex.nil;
  }
  if (kex.isCons(a0)) {
    const _ir_T$1 = (n_i44_ir_B$2) => {
      return kex.add(n_i44_ir_B$2, a0.head);
    }
    const _ir_T$3 = kex_blocks_map_List__block1$0(a0.tail);
    return new kex.Cons(_ir_T$1, _ir_T$3);
  }
  kex.noClause();
}

// kex_blocks:map/List__block2/1
function kex_blocks_map_List__block2$0(a0) {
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

// kex_blocks:counted/1
function kex_blocks_counted$0(a0) {
  const _ir_T$1 = (n$2, _ir_BlockState$3) => {
    const _ir_count$4 = kex.add(_ir_BlockState$3, n$2);
    return [_ir_count$4, _ir_count$4];
  }
  const _ir_T$5 = (_ir_Block$6) => {
    const outer_site_6$7 = kex.value_enter("blocks.kex:8:16");
    const placed_6$8 = kex_prelude_each_List$9(a0, _ir_Block$6);
    return kex.value_leave(outer_site_6$7, placed_6$8);
  }
  const t$10 = kex.fun_threadState(_ir_T$1, 0, _ir_T$5);
  if (kex.isTuple(t$10, 2)) {
    return t$10[1];
  }
  return kex.fun_patternMismatch("blocks.kex:11:10: ", t$10);
}

// kex_blocks:twice/2
function kex_blocks_twice$0(a0, a1) {
  const _ir_T$1 = kex.apply(a1, a0);
  return kex.apply(a1, _ir_T$1);
}

