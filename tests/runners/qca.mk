COMPONENT_NAME = QCA

SRC_FILES = \
	../src/qca.c \
	../external/libmcu/modules/common/src/ringbuf.c \

TEST_SRC_FILES = \
	src/qca_test.cpp \
	src/test_all.cpp \

INCLUDE_DIRS = \
	$(CPPUTEST_HOME)/include \
	../include \
	../external/libmcu/modules/common/include \
	../external/libmcu/interfaces/spi/include \

MOCKS_SRC_DIRS =
CPPUTEST_CPPFLAGS = -DQCA_TEST_DEVICE_INIT

include runners/MakefileRunner
