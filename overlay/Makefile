#---------------------------------------------------------------------------------
# AnyCloud 的 Tesla overlay：在 Tesla 菜单里显示后台下载进度。
#
# 必须在 devkitPro 容器里编（scripts/build_overlay.sh），跟 sysmodule 一样。
#
# 用 libtesla（overlay/include/tesla.hpp）：层创建、按键组合、显示/隐藏它都处理
# 好了，自己写一遍只会得到跟其它 overlay 不一致的手感。头文件是 header-only 的，
# 跟着仓库走，不依赖外部包。
#---------------------------------------------------------------------------------
.SUFFIXES:
#---------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

#---------------------------------------------------------------------------------
APP_TITLE			:=		AnyCloud
APP_VERSION 		:= 		1.0.0
TARGET		:=		ovl-anycloud
BUILD		:=		build
SOURCES		:=		source
INCLUDES	:=		include

# overlay 由 Tesla 菜单加载，不出现在桌面图标里 —— 不要图标。
NO_ICON		:=		1

#---------------------------------------------------------------------------------
ARCH	:=	-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

CFLAGS	:=	-Wall -Werror -O2 -ffunction-sections -fdata-sections \
			$(ARCH) $(DEFINES)

CFLAGS	+=	$(INCLUDE) -D__SWITCH__

# libtesla 的 example 就是这么编的：不用异常，省掉一套展开表。
CXXFLAGS	:=	$(CFLAGS) -fno-exceptions -std=c++20

ASFLAGS	:=	-g $(ARCH)
LDFLAGS	=	-specs=$(DEVKITPRO)/libnx/switch.specs $(ARCH) \
			-Wl,-Map,$(notdir $*.map) -Wl,--gc-sections

LIBS	:=	-lnx

LIBDIRS	:= $(PORTLIBS) $(LIBNX)

#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)

export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir))

export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES	:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))

# 链接走编译器而不是裸 ld：LDFLAGS 里有 -specs=switch.specs，那是 gcc 的参数，
# ld 认不了。base_tools 只导出 CC/CXX/AS/AR，没有 LD。
ifeq ($(strip $(CPPFILES)),)
	export LD	:=	$(CC)
else
	export LD	:=	$(CXX)
endif

export OFILES_SRC	:=	$(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES 	:=	$(OFILES_SRC)

export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			-I$(CURDIR)/$(BUILD)

export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

export APP_TITLE	:=	$(APP_TITLE)
export APP_VERSION	:=	$(APP_VERSION)

# --nacp 不能少。Tesla 菜单的 getOverlayInfo() 依次读 NroHeader → NroAssetHeader
# → NacpStruct 来拿显示名，读不到 nacp 就返回 ResultParseError，而 rebuildUI()
# 对失败的处理是 continue —— 整项静默消失。真机上「菜单里没有这一项」就是这么来
# 的：overlay 建得好好的，只是没带名字。
ifeq ($(strip $(NO_NACP)),)
	export NROFLAGS += --nacp=$(CURDIR)/$(TARGET).nacp
endif

.PHONY: $(BUILD) clean all

#---------------------------------------------------------------------------------
all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).ovl $(TARGET).nacp $(TARGET).elf

#---------------------------------------------------------------------------------
else
.PHONY:	all

DEPENDS	:=	$(OFILES:.o=.d)

all	:	$(OUTPUT).ovl

$(OUTPUT).ovl	:	$(OUTPUT).elf $(OUTPUT).nacp
	@elf2nro $< $@ $(NROFLAGS)
	@echo "built ... $(notdir $(OUTPUT).ovl)"

$(OUTPUT).elf	:	$(OFILES)

$(OFILES_SRC)	: $(HFILES_BIN)

-include $(DEPENDS)

endif
#---------------------------------------------------------------------------------------