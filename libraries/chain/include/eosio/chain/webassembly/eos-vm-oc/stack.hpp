#pragma once

#include <cstddef>
#include <type_traits>

// Defined in AddressSanitizer builds, which must be told when execution moves to another stack.
#if defined(__SANITIZE_ADDRESS__)
#define EOSVMOC_ASAN_FIBERS 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define EOSVMOC_ASAN_FIBERS 1
#endif
#endif
#ifdef EOSVMOC_ASAN_FIBERS
#include <sanitizer/common_interface_defs.h>
#endif

namespace eosio { namespace chain { namespace eosvmoc {

extern "C" void eosvmoc_switch_stack(void* stack, void(*fn)(void*), void* data);

// Allows wasm code to run with a stack whose size can be adjusted based
// on the configurable max_call_depth.  It is assumed that max_call_depth
// is rarely changed.
struct execution_stack {
   // Must match the limit enforced by codegen.
   static constexpr std::size_t max_bytes_per_frame = 16*1024;

   void * stack_top = nullptr;
   std::size_t stack_size = 0;
   // Assume that the default stack is large enough if we can't consume more than 4 MB
   std::size_t call_depth_limit = 4*1024*1024 / max_bytes_per_frame;

   execution_stack() = default;
   execution_stack(const execution_stack&) = delete;
   execution_stack& operator=(const execution_stack&) = delete;

   void reset(std::size_t max_call_depth);
   void reset();

   /// Run `f` on the execution stack, or on the caller's stack when none is mapped.
   /// `f` must return normally: the stack switch carries no unwind information, so an exception cannot cross it.
   /// A `siglongjmp` out of `f` must target a `sigsetjmp` called inside `f`, never one on the caller's stack.
   template<typename F>
   void run(F&& f) {
      if (stack_top) {
#ifdef EOSVMOC_ASAN_FIBERS
         // AddressSanitizer tracks one stack per thread. Unless told about the switch, it measures a siglongjmp made
         // on the execution stack against the caller's stack bounds, skips its cleanup ("ASan is ignoring requested
         // __asan_handle_no_return") and leaves the redzones of the frames jumped over poisoned, which later reports
         // as a false stack-buffer-overflow. Every siglongjmp out of `f` lands on the execution stack, so the switch
         // is entered and left exactly once per call.
         struct call {
            std::remove_reference_t<F>& f;
            const void* caller_bottom = nullptr;
            std::size_t caller_size   = 0;
         } c{f};
         void* caller_fake_stack = nullptr;
         __sanitizer_start_switch_fiber(&caller_fake_stack, static_cast<char*>(stack_top) - stack_size, stack_size);
         eosvmoc_switch_stack(stack_top, [](void* data) {
            auto& c = *static_cast<call*>(data);
            __sanitizer_finish_switch_fiber(nullptr, &c.caller_bottom, &c.caller_size);
            c.f();
            __sanitizer_start_switch_fiber(nullptr, c.caller_bottom, c.caller_size);
         }, &c);
         __sanitizer_finish_switch_fiber(caller_fake_stack, nullptr, nullptr);
#else
         eosvmoc_switch_stack(stack_top, [](void* data) { (*static_cast<F*>(data))(); }, &f);
#endif
      } else {
         f();
      }
   }

   ~execution_stack() {
      reset();
   }
};

}}}
