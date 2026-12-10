CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -pthread
LDLIBS   ?= -lsqlite3
TARGET   := gateway
SRCS     := $(wildcard src/*.cpp)
OBJS     := $(SRCS:.cpp=.o)
HDRS     := $(wildcard include/*.h)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJS) $(LDLIBS)

%.o: %.cpp $(HDRS)
	$(CXX) $(CXXFLAGS) -Iinclude -c -o $@ $<

run: $(TARGET)
	./$(TARGET) -c etc/gateway.conf

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean run
