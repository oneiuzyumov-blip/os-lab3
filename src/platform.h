#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

std::int64_t mono_ms();
void sleep_ms(std::int64_t ms);
void timestamp(char *buffer, std::size_t size);
std::int64_t my_pid();
bool process_alive(std::int64_t pid);
std::string self_path();

// Call input_prepare before starting the timer, then input_ready in main.
bool input_prepare();
bool input_ready();
void input_close();
void copy_ignore_interrupt();
using InputLine = bool (*)(const std::string &);
void read_input(InputLine on_line);
