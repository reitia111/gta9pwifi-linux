# The logic is Rust, linked into a C module. The kernel is built without CONFIG_RUST, so the compiler is called here, with the
# flags that the kernel uses for its own Rust code. The core library is compiled from the compiler's own source and only for
# its inlined parts: the finished object may not need a single function from it, which the last step checks.
obj-m += cx25890h_charger.o
cx25890h_charger-y := cx25890h_main.o fc.o

ifneq ($(KERNELRELEASE),)
# FC_CORE may point to a core library source elsewhere, else the compiler needs its rust-src component. Rust 1.85 or newer.
FC_RUSTC ?= rustc
FC_CORE ?= $(shell $(FC_RUSTC) --print sysroot)/lib/rustlib/src/rust/library/core/src/lib.rs
FC_FLAGS := --edition 2024 --target=aarch64-unknown-none-softfloat -Cpanic=abort -Cembed-bitcode=n -Clto=n \
	-Cforce-unwind-tables=n -Ccodegen-units=1 -Csymbol-mangling-version=v0 -Crelocation-model=static \
	-Zfunction-sections=n -Copt-level=2 -Cdebug-assertions=n -Coverflow-checks=n -Cforce-frame-pointers=y \
	-Zbranch-protection=pac-ret -Zllvm_module_flag=frame-pointer:u32:2:max --sysroot=/dev/null
FC_RUN = RUSTC_BOOTSTRAP=1 $(FC_RUSTC) $(FC_FLAGS)

quiet_cmd_fc_core = RUSTC   $@
      cmd_fc_core = $(FC_RUN) --crate-name core --crate-type rlib --cfg no_fp_fmt_parse --cap-lints allow \
	--emit=metadata,link --out-dir $(obj) $(FC_CORE) && \
	$(FC_RUN) --crate-name compiler_builtins --crate-type rlib --emit=metadata,link --out-dir $(obj) -L $(obj) \
	$(src)/compiler_builtins.rs

quiet_cmd_fc = RUSTC   $@
      cmd_fc = $(FC_RUN) --crate-name fc --crate-type rlib -Dwarnings -Aunexpected_cfgs --emit=obj -L $(obj) -o $@ $< && \
	if $(NM) -u $@ | grep -v ' \(memcpy\|memset\)$$'; then echo "fc.o needs something the kernel does not have" >&2; \
	rm -f $@; exit 1; fi

$(obj)/libcore.rlib: $(src)/compiler_builtins.rs FORCE
	$(call if_changed,fc_core)

$(obj)/fc.o: $(src)/fc.rs $(src)/fc_pd.rs $(src)/fc_charge.rs $(obj)/libcore.rlib FORCE
	$(call if_changed,fc)

targets += libcore.rlib fc.o
clean-files += libcore.rlib libcore.rmeta libcompiler_builtins.rlib libcompiler_builtins.rmeta
endif

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
