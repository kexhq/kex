; Compile with: clang -O2 -std=c++20 -fno-exceptions -Wno-override-module <this file> kex_runtime.cxx $(pkg-config --cflags --libs gmp) -lm

%Text = type { ptr, i64 }
%Shape = type { %Text, i64, %Text, %Text, %Text, ptr, ptr, ptr, ptr }
@constant.0 = internal global i64 0 ; Kex.Unit
@kex_shapes = constant [0 x %Shape] zeroinitializer
@kex_shape_count = constant i64 0
@kex_calls = constant [7 x ptr] [ptr @call.0, ptr @call.1, ptr @call.2, ptr @call.3, ptr @call.4, ptr @call.5, ptr @call.6]
@bytes.4 = private constant [8 x i8] c"Kex.Unit"

declare i64 @kex_atom(ptr, i64)
declare i64 @kex_call(i64, i64)
declare i64 @kex_test_maybe_print_summary()
declare i64 @kex_tuple(i64)
declare ptr @kex_code(i64, i64)
declare void @kex_finish()
declare void @kex_no_clause() noreturn
declare void @kex_set_part(i64, i64, i64)
declare void @kex_start()

define internal tailcc i64 @"kex_whole:main/0"() {
entry:
  %v1 = call i64 @kex_test_maybe_print_summary()
  %v2 = load i64, ptr @constant.0
  ret i64 %v2
l0:
  call void @kex_no_clause()
  unreachable
}

define i64 @kex_apply0(i64 %self) {
  %code = call ptr @kex_code(i64 %self, i64 0)
  %result = call tailcc i64 %code(i64 %self)
  ret i64 %result
}

define internal tailcc i64 @call.0(i64 %self) {
  %args = call i64 @kex_tuple(i64 0)
  %result = call i64 @kex_call(i64 %self, i64 %args)
  ret i64 %result
}

define i64 @kex_apply1(i64 %self, i64 %a0) {
  %code = call ptr @kex_code(i64 %self, i64 1)
  %result = call tailcc i64 %code(i64 %self, i64 %a0)
  ret i64 %result
}

define internal tailcc i64 @call.1(i64 %self, i64 %a0) {
  %args = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %args, i64 0, i64 %a0)
  %result = call i64 @kex_call(i64 %self, i64 %args)
  ret i64 %result
}

define i64 @kex_apply2(i64 %self, i64 %a0, i64 %a1) {
  %code = call ptr @kex_code(i64 %self, i64 2)
  %result = call tailcc i64 %code(i64 %self, i64 %a0, i64 %a1)
  ret i64 %result
}

define internal tailcc i64 @call.2(i64 %self, i64 %a0, i64 %a1) {
  %args = call i64 @kex_tuple(i64 2)
  call void @kex_set_part(i64 %args, i64 0, i64 %a0)
  call void @kex_set_part(i64 %args, i64 1, i64 %a1)
  %result = call i64 @kex_call(i64 %self, i64 %args)
  ret i64 %result
}

define i64 @kex_apply3(i64 %self, i64 %a0, i64 %a1, i64 %a2) {
  %code = call ptr @kex_code(i64 %self, i64 3)
  %result = call tailcc i64 %code(i64 %self, i64 %a0, i64 %a1, i64 %a2)
  ret i64 %result
}

define internal tailcc i64 @call.3(i64 %self, i64 %a0, i64 %a1, i64 %a2) {
  %args = call i64 @kex_tuple(i64 3)
  call void @kex_set_part(i64 %args, i64 0, i64 %a0)
  call void @kex_set_part(i64 %args, i64 1, i64 %a1)
  call void @kex_set_part(i64 %args, i64 2, i64 %a2)
  %result = call i64 @kex_call(i64 %self, i64 %args)
  ret i64 %result
}

define i64 @kex_apply4(i64 %self, i64 %a0, i64 %a1, i64 %a2, i64 %a3) {
  %code = call ptr @kex_code(i64 %self, i64 4)
  %result = call tailcc i64 %code(i64 %self, i64 %a0, i64 %a1, i64 %a2, i64 %a3)
  ret i64 %result
}

define internal tailcc i64 @call.4(i64 %self, i64 %a0, i64 %a1, i64 %a2, i64 %a3) {
  %args = call i64 @kex_tuple(i64 4)
  call void @kex_set_part(i64 %args, i64 0, i64 %a0)
  call void @kex_set_part(i64 %args, i64 1, i64 %a1)
  call void @kex_set_part(i64 %args, i64 2, i64 %a2)
  call void @kex_set_part(i64 %args, i64 3, i64 %a3)
  %result = call i64 @kex_call(i64 %self, i64 %args)
  ret i64 %result
}

define i64 @kex_apply5(i64 %self, i64 %a0, i64 %a1, i64 %a2, i64 %a3, i64 %a4) {
  %code = call ptr @kex_code(i64 %self, i64 5)
  %result = call tailcc i64 %code(i64 %self, i64 %a0, i64 %a1, i64 %a2, i64 %a3, i64 %a4)
  ret i64 %result
}

define internal tailcc i64 @call.5(i64 %self, i64 %a0, i64 %a1, i64 %a2, i64 %a3, i64 %a4) {
  %args = call i64 @kex_tuple(i64 5)
  call void @kex_set_part(i64 %args, i64 0, i64 %a0)
  call void @kex_set_part(i64 %args, i64 1, i64 %a1)
  call void @kex_set_part(i64 %args, i64 2, i64 %a2)
  call void @kex_set_part(i64 %args, i64 3, i64 %a3)
  call void @kex_set_part(i64 %args, i64 4, i64 %a4)
  %result = call i64 @kex_call(i64 %self, i64 %args)
  ret i64 %result
}

define i64 @kex_apply6(i64 %self, i64 %a0, i64 %a1, i64 %a2, i64 %a3, i64 %a4, i64 %a5) {
  %code = call ptr @kex_code(i64 %self, i64 6)
  %result = call tailcc i64 %code(i64 %self, i64 %a0, i64 %a1, i64 %a2, i64 %a3, i64 %a4, i64 %a5)
  ret i64 %result
}

define internal tailcc i64 @call.6(i64 %self, i64 %a0, i64 %a1, i64 %a2, i64 %a3, i64 %a4, i64 %a5) {
  %args = call i64 @kex_tuple(i64 6)
  call void @kex_set_part(i64 %args, i64 0, i64 %a0)
  call void @kex_set_part(i64 %args, i64 1, i64 %a1)
  call void @kex_set_part(i64 %args, i64 2, i64 %a2)
  call void @kex_set_part(i64 %args, i64 3, i64 %a3)
  call void @kex_set_part(i64 %args, i64 4, i64 %a4)
  call void @kex_set_part(i64 %args, i64 5, i64 %a5)
  %result = call i64 @kex_call(i64 %self, i64 %args)
  ret i64 %result
}

define i32 @main(i32 %argc, ptr %argv) {
  call void @kex_start()
  %v3 = call i64 @kex_atom(ptr @bytes.4, i64 8)
  store i64 %v3, ptr @constant.0
  %result = call tailcc i64 @"kex_whole:main/0"()
  call void @kex_finish()
  ret i32 0
}
