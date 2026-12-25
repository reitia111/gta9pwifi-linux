# sm6375.o uses the private icc-rpm.h and icc-common.h of the mainline drivers.
ccflags-y += -I$(srctree)/drivers/interconnect/qcom
obj-m := icc_sm6375.o
icc_sm6375-y := sm6375.o tab-icc.dtbo.o tab-icc-votes.dtbo.o tab-icc-cpu.dtbo.o tab-icc-votes-cpu.dtbo.o
