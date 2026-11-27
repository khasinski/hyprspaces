CXX      ?= g++
CXXFLAGS ?= -O2
PKGS      = hyprland pixman-1 libdrm pangocairo libinput wayland-server xkbcommon lua

all: hyprspaces.so

hyprspaces.so: hyprspaces.cpp
	$(CXX) -std=c++2b -shared -fPIC -Wall $(CXXFLAGS) -o $@ $< $(shell pkg-config --cflags --libs $(PKGS))

clean:
	rm -f hyprspaces.so

.PHONY: all clean
