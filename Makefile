# Compiler and flags
CC = gcc
CFLAGS = -Wall -Wextra -g

TARGET = desktop_agent
SRCS = main.cpp tools.cpp agent.cpp agent.cpp vertex_client.cpp prompts.cpp sandbox.cpp http.cpp fs_ops.cpp config.cpp
OBJS = $(SRCS:.cpp=.o)

all: $(TARGET)

# Link object files into the final executable
$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.cpp
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean