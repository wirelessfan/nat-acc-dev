CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Iinclude -Imodels -Icores
SYSTEMC_HOME ?= /usr

INC_SC   := -I$(SYSTEMC_HOME)/include
LIB_SC   := -L$(SYSTEMC_HOME)/lib -L$(SYSTEMC_HOME)/lib-linux64 -lsystemc -lpthread

TARGET   := u380_vp
SRCS     := src/sc_main.cpp

all: $(TARGET)

$(TARGET): $(SRCS) include/*.h include/*.hpp models/*.hpp cores/*.hpp
	$(CXX) $(CXXFLAGS) $(INC_SC) $(SRCS) -o $(TARGET) $(LIB_SC)

run: $(TARGET)
	./$(TARGET) --sim-us 3000 --latency-cyc 300 --dma2-bw-mbps 200 --trace-out u380_trace.json

clean:
	rm -f $(TARGET) u380_trace.json

.PHONY: all run clean
