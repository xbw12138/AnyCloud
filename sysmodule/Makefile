#---------------------------------------------------------------------------------
# AnyCloud Pro sysmodule：后台下载。
#
# 必须在 devkitPro 容器里编（scripts/build_sysmodule.sh）：本机 /opt/devkitpro 的
# libcurl.a 没带 TLS（nm 里找不到 SSL_ / mbedtls_ 符号），而夸克 / 115 / 百度全是
# https。镜像里那份才链得上 -lmbedtls。
#---------------------------------------------------------------------------------
.SUFFIXES:
#---------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

#---------------------------------------------------------------------------------
TARGET		:=	anycloud
BUILD		:=	build
SOURCES		:=	source
INCLUDES	:=	source

# 有 NPDM 配置时输出 anycloud.nsp（sysmodule）
CONFIG_JSON := anycloud.json

#---------------------------------------------------------------------------------
ARCH	:=	-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

CFLAGS	:=	-Wall -Werror -O2 -ffunction-sections -fdata-sections \
			$(ARCH) $(DEFINES)

CFLAGS	+=	$(INCLUDE) -D__SWITCH__

ASFLAGS	:=	-g $(ARCH)
LDFLAGS	=	-specs=$(DEVKITPRO)/libnx/switch.specs $(ARCH) \
			-Wl,-Map,$(notdir $*.map) -Wl,--gc-sections

# ffmpeg 的库连带它们各自的依赖，交给 pkg-config 展开，别在这里手抄一遍。
PKG_CONFIG := $(DEVKITPRO)/portlibs/switch/bin/aarch64-none-elf-pkg-config
FFLAGS	:=	$(shell $(PKG_CONFIG) --cflags libavformat libavcodec libswresample 2>/dev/null)
FLIBS	:=	$(shell $(PKG_CONFIG) --libs libavformat libavcodec libswresample 2>/dev/null)

# -lnx 放最后：ffmpeg 的 nvtegra 硬件路径要 nvMapCreate / mmuRequestGet 这些
# 符号，它们由 libnx 提供，链接顺序反了就是 undefined reference。
#
# 默认不链 ffmpeg：真机上带上它的完整版（10 MB）在 boot2 阶段就崩，一行日志都
# 写不出来；去掉之后 416 KB 能完整跑完启动链。分界就在镜像大小上 —— libavformat
# 一进去就连带拉进 avcodec / avutil / swresample 共 9.5 MB，而 boot2 映射不下
# 这么大的 text/data 段。WITH_FFMPEG=1 留给以后拆第二个模块时用。
LIBS	:= -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz -lnx

ifdef WITH_FFMPEG
LIBS	:= -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz $(FLIBS) -lnx
else
CFLAGS	+= -DANYCLOUD_NO_FFMPEG
endif

LIBDIRS	:= $(PORTLIBS) $(LIBNX)

#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)

export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir))

export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
SFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))

# 链接走编译器而不是裸 ld：LDFLAGS 里有 -specs=switch.specs，那是 gcc 的参数，
# ld 认不了（会把 -mtp=soft 当成 emulation mode）。base_tools 只导出
# CC/CXX/AS/AR，没有 LD，不写的话 make 会退回系统的 /usr/bin/ld。
export LD	:=	$(CC)

export OFILES_SRC	:=	$(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES 	:=	$(OFILES_SRC)

export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			$(FFLAGS) \
			-I$(CURDIR)/$(BUILD)

export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

export APP_JSON := $(TOPDIR)/$(CONFIG_JSON)

.PHONY: $(BUILD) clean all

#---------------------------------------------------------------------------------
all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).nsp $(TARGET).nso $(TARGET).npdm $(TARGET).elf

#---------------------------------------------------------------------------------
else
.PHONY:	all

DEPENDS	:=	$(OFILES:.o=.d)

all	:	$(OUTPUT).nsp

$(OUTPUT).nsp	:	$(OUTPUT).nso $(OUTPUT).npdm

$(OUTPUT).nso	:	$(OUTPUT).elf

$(OUTPUT).elf	:	$(OFILES)

$(OFILES_SRC)	: $(HFILES_BIN)

-include $(DEPENDS)

endif
#---------------------------------------------------------------------------------------