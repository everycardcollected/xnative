OUT ?= /tmp/bvhx/build
CF = -std=c23 -O2 -ffp-contract=off -Wall -Wextra -Werror
all: $(OUT)/bvh_test $(OUT)/bvh_bench $(OUT)/bvh.metallib
$(OUT)/bvh_test: bvh_test.c bvh_cases.c bvh_fixture.c bvh_ref.c bvh_fixture.h bvh_cases.h ; @mkdir -p $(OUT); clang $(CF) -fsanitize=address,undefined -o $@ bvh_test.c bvh_cases.c bvh_fixture.c bvh_ref.c
$(OUT)/bvh_bench: bvh_bench.m bvh_cases.c bvh_fixture.c bvh_ref.c bvh_fixture.h bvh_cases.h ; @mkdir -p $(OUT); clang $(CF) -fobjc-arc -framework Foundation -framework Metal -o $@ bvh_bench.m bvh_cases.c bvh_fixture.c bvh_ref.c
$(OUT)/bvh.metallib: bvh_metal.metal ; @mkdir -p $(OUT); xcrun metal -std=metal4.0 -O2 -fno-fast-math -ffp-contract=off -Wall -Werror -o $@ bvh_metal.metal
