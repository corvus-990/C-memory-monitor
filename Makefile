COMPILE = gcc
FLAGS = -fPIC -shared -Wall

mm: memory_monitor.c
	$(COMPILE) $(FLAGS) $< -o mm.so