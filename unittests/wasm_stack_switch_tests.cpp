#include <eosio/chain/webassembly/eos-vm-oc/stack.hpp>
#include <eosio/vm/allocator.hpp>

#include <boost/test/unit_test.hpp>

#include <cstddef>
#include <cstdint>

// Defined in AddressSanitizer builds, where these tests also check that ASan is told about each stack switch.
#if defined(__SANITIZE_ADDRESS__)
#define WASM_STACK_SWITCH_TESTS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define WASM_STACK_SWITCH_TESTS_ASAN 1
#endif
#endif
#ifdef WASM_STACK_SWITCH_TESTS_ASAN
#include <sanitizer/asan_interface.h>
#endif

namespace {

/// A max_call_depth deeper than the caller's stack is assumed to hold, so execution_stack maps a stack of its own.
constexpr std::size_t mapped_call_depth = 1024;
/// More than the 4 MiB stack_allocator leaves to the caller's stack, so it maps a stack of its own.
constexpr std::size_t mapped_stack_bytes = 8 * 1024 * 1024;
/// Bytes of its own frame the probe poisons; a multiple of ASan's 8-byte shadow granularity.
constexpr std::size_t probe_bytes = 64;

/// What probe() saw on the stack it ran on.
struct probe_result {
   std::uintptr_t frame         = 0;     ///< An address in the probe's frame, taken while the frame was live.
   bool           asan_poisoned = false; ///< In ASan builds: whether poisoning that frame took effect.
   bool           asan_cleared  = false; ///< In ASan builds: whether a no-return call then cleared the poison.
};

/// Poisons part of its own frame, as the redzones of the frames a siglongjmp jumps over are, then makes the call
/// AddressSanitizer makes before every siglongjmp and throw. ASan clears the stack it is on from the stack pointer up,
/// but only when it knows which stack that is: on a stack it was not told about it skips the cleanup ("ASan is ignoring
/// requested __asan_handle_no_return") and the poison stays.
///
/// Not instrumented, so `frame_bytes` is on the real stack: ASan's stack-use-after-return detection would otherwise
/// place it on a heap-allocated fake stack, which no stack cleanup touches. Whether the poisoning took effect is
/// recorded too: with ASan's `allow_user_poisoning=0` it does nothing, and the cleanup check would pass vacuously.
[[gnu::noinline, gnu::no_sanitize_address]] probe_result probe() {
   alignas(16) char frame_bytes[probe_bytes];
   probe_result     result{reinterpret_cast<std::uintptr_t>(frame_bytes)};
#ifdef WASM_STACK_SWITCH_TESTS_ASAN
   __asan_poison_memory_region(frame_bytes, sizeof(frame_bytes));
   result.asan_poisoned = __asan_region_is_poisoned(frame_bytes, sizeof(frame_bytes)) != nullptr;
   __asan_handle_no_return();
   result.asan_cleared = __asan_region_is_poisoned(frame_bytes, sizeof(frame_bytes)) == nullptr;
   __asan_unpoison_memory_region(frame_bytes, sizeof(frame_bytes));
#endif
   return result;
}

/// Whether `address` lies in the `size` bytes below `top`.
bool on_stack(std::uintptr_t address, const void* top, std::size_t size) {
   const auto top_address = reinterpret_cast<std::uintptr_t>(top);
   return address < top_address && address >= top_address - size;
}

} // namespace

BOOST_AUTO_TEST_SUITE(wasm_stack_switch_tests)

// The probe on the thread's own stack, where ASan always knows the bounds: a failure below is the stack switch's.
BOOST_AUTO_TEST_CASE(thread_stack) {
   const probe_result result = probe();
   BOOST_CHECK(result.frame != 0);
#ifdef WASM_STACK_SWITCH_TESTS_ASAN
   BOOST_REQUIRE(result.asan_poisoned);
   BOOST_CHECK(result.asan_cleared);
#endif
}

// eos-vm-jit runs generated code on the stack stack_allocator maps when a module's worst case outgrows the caller's.
BOOST_AUTO_TEST_CASE(eos_vm_jit_stack_allocator) {
#ifdef __x86_64__
   eosio::vm::stack_allocator stack(mapped_stack_bytes);
   BOOST_REQUIRE(stack.top() != nullptr);
   probe_result result;
   stack.run([&] { result = probe(); });
   BOOST_CHECK(on_stack(result.frame, stack.top(), mapped_stack_bytes));
#ifdef WASM_STACK_SWITCH_TESTS_ASAN
   BOOST_REQUIRE(result.asan_poisoned);
   BOOST_CHECK(result.asan_cleared);
#endif
#endif
}

// EOS VM OC runs wasm on the stack execution_stack maps once max_call_depth outgrows the caller's stack.
BOOST_AUTO_TEST_CASE(eos_vm_oc_execution_stack) {
#ifdef EOSIO_EOS_VM_OC_RUNTIME_ENABLED
   eosio::chain::eosvmoc::execution_stack stack;
   stack.reset(mapped_call_depth);
   BOOST_REQUIRE(stack.stack_top != nullptr);
   probe_result result;
   stack.run([&] { result = probe(); });
   BOOST_CHECK(on_stack(result.frame, stack.stack_top, stack.stack_size));
#ifdef WASM_STACK_SWITCH_TESTS_ASAN
   BOOST_REQUIRE(result.asan_poisoned);
   BOOST_CHECK(result.asan_cleared);
#endif
#endif
}

BOOST_AUTO_TEST_SUITE_END()
