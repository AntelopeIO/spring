#include <boost/test/unit_test.hpp>

#include <eosio/producer_plugin/producer_plugin.hpp>

#include <eosio/testing/tester.hpp>

#include <eosio/chain/application.hpp>
#include <eosio/chain/config.hpp>
#include <eosio/chain/contract_types.hpp>
#include <eosio/chain/exceptions.hpp>
#include <eosio/chain/genesis_state.hpp>
#include <eosio/chain/trace.hpp>
#include <eosio/chain/transaction_metadata.hpp>
#include <eosio/chain/unapplied_transaction_queue.hpp>

#include <fc/io/json.hpp>
#include <fc/scoped_exit.hpp>
#include <fc/utility.hpp>

#include <boost/asio/post.hpp>

#include <atomic>
#include <chrono>
#include <deque>
#include <future>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>

namespace {

using namespace eosio;
using namespace eosio::chain;
using fc::size_literals::operator""_MiB;
using namespace std::chrono_literals;

// incoming-transaction-queue-size-mb for the node: the smallest the option takes
constexpr uint16_t queue_size_mb = 1;
// block net limit the genesis sets, small enough that the queued transactions take several full blocks
constexpr uint32_t max_block_net_usage = 64 * 1024;
// lifetime of every pushed transaction, long enough that none expires during the test
constexpr auto trx_lifetime = fc::minutes(5);
// upper bound on every wait
constexpr auto wait_timeout = 60s;
// blocks produced before the test starts pushing
constexpr uint32_t warmup_blocks = 3;
// empty blocks after the last answer, so an extra answer from a transaction executed late would show
constexpr uint32_t trailing_empty_blocks = 3;
// each transaction is a native newaccount by eosio, which runs on a chain with no contracts; a unique account name
// makes every transaction unique
constexpr std::string_view new_account_prefix = "qfull";
// letters after new_account_prefix, which fill an account name's 12 characters
constexpr size_t new_account_suffix_length = 7;
constexpr std::string_view new_account_letters = "abcdefghijklmnopqrstuvwxyz";

// @return a name for an account no earlier call returned
account_name next_new_account() {
   static uint64_t next_id = 0;
   std::string     name(new_account_prefix);
   uint64_t        id = next_id++;
   for (size_t i = 0; i < new_account_suffix_length; ++i, id /= new_account_letters.size())
      name += new_account_letters[id % new_account_letters.size()];
   return account_name(name);
}

// the answers one pushed transaction received
struct trx_answers {
   transaction_id_type   id;              // set before the push
   std::atomic<uint32_t> count{0};
   std::atomic<bool>     refused{false};  // answered with tx_resource_exhaustion
   std::atomic<bool>     executed{false}; // answered with a trace without an exception
   std::string           error;           // any other answer, written on the main thread, read after it has joined
};

// polls pred until it holds or timeout passes
template <typename Pred>
bool wait_until(Pred&& pred, std::chrono::milliseconds timeout = wait_timeout) {
   const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + timeout;
   while (!pred()) {
      if (std::chrono::steady_clock::now() > end)
         return false;
      std::this_thread::sleep_for(10ms);
   }
   return true;
}

// a running producing node: pushes it p2p transactions signed by eosio@active and records their answers
class queue_full_node {
public:
   queue_full_node(appbase::scoped_app& app, producer_plugin* prod, chain_plugin* chain, const private_key_type& key)
      : app(app), prod(prod), chain(chain), key(key), chain_id(chain->get_chain_id()) {}

   appbase::scoped_app&    app;
   producer_plugin*        prod;
   chain_plugin*           chain;
   const private_key_type  key;
   const chain_id_type     chain_id;
   std::deque<trx_answers> answers;

   // runs f on the main thread and returns its result; f can still run after a timeout has made this return, so it
   // captures by value or only state that outlives the app thread
   template <typename F>
   auto on_main_thread(F f) {
      using result_t = std::invoke_result_t<F&>;
      auto                  result     = std::make_shared<std::promise<result_t>>();
      std::future<result_t> result_fut = result->get_future();
      app->executor().post(priority::high, exec_queue::read_write, [result, f]() mutable { result->set_value(f()); });
      BOOST_REQUIRE(result_fut.wait_for(wait_timeout) == std::future_status::ready);
      return result_fut.get();
   }

   // runs f while a task of the highest priority holds the main thread, then lets the main thread go
   template <typename F>
   void with_main_thread_held(F&& f) {
      auto held    = std::make_shared<std::promise<void>>();
      auto release = std::make_shared<std::promise<void>>();
      std::future<void> held_fut = held->get_future();
      app->executor().post(priority::highest, exec_queue::read_write,
                           [held, released = release->get_future().share()]() {
                              held->set_value();
                              released.wait();
                           });
      auto on_exit = fc::make_scoped_exit([release]() { release->set_value(); });
      BOOST_REQUIRE(held_fut.wait_for(wait_timeout) == std::future_status::ready);
      f();
   }

   // returns once the chain thread pool, run by one thread (--chain-threads 1), has run everything posted to it before
   void wait_for_chain_thread_pool() {
      auto              done     = std::make_shared<std::promise<void>>();
      std::future<void> done_fut = done->get_future();
      boost::asio::post(chain->chain().get_thread_pool(), [done]() { done->set_value(); });
      BOOST_REQUIRE(done_fut.wait_for(wait_timeout) == std::future_status::ready);
   }

   // @return a transaction, authorized by eosio@active, of a native newaccount by eosio for a new account
   packed_transaction_ptr make_trx() const {
      const authority    new_account_auth(key.get_public_key());
      signed_transaction trx;
      trx.expiration = fc::time_point_sec{fc::time_point::now() + trx_lifetime};
      trx.actions.emplace_back(vector<permission_level>{{config::system_account_name, config::active_name}},
                               newaccount{.creator = config::system_account_name,
                                          .name    = next_new_account(),
                                          .owner   = new_account_auth,
                                          .active  = new_account_auth});
      trx.sign(key, chain_id);
      return std::make_shared<packed_transaction>(std::move(trx));
   }

   // @return transactions enough to fill the queue twice, each sized the way the queue counts it
   size_t twice_queue_capacity() const {
      unapplied_transaction_queue q;
      q.add_incoming(transaction_metadata::create_no_recover_keys(make_trx(), transaction_metadata::trx_type::input),
                     false, false, {});
      return 2 * queue_size_mb * 1_MiB / q.size_in_bytes();
   }

   // pushes n new transactions the way net_plugin does, from this thread, recording each answer
   void push(size_t n) {
      for (size_t i = 0; i < n; ++i) {
         trx_answers& a = answers.emplace_back();
         packed_transaction_ptr trx = make_trx();
         a.id = trx->id();
         chain->accept_transaction(trx, [&a](const next_function_variant<transaction_trace_ptr>& result) {
            ++a.count;
            if (const auto* ex = std::get_if<fc::exception_ptr>(&result)) {
               if ((*ex)->code() == tx_resource_exhaustion::code_value)
                  a.refused = true;
               else
                  a.error = (*ex)->to_string();
            } else if (const auto* trace = std::get_if<transaction_trace_ptr>(&result)) {
               if (!(*trace)->except)
                  a.executed = true;
               else
                  a.error = (*trace)->except->to_string();
            }
         });
      }
   }

   size_t count_refused() const {
      size_t n = 0;
      for (const auto& a : answers)
         n += a.refused.load() ? 1 : 0;
      return n;
   }

   size_t count_answered() const {
      size_t n = 0;
      for (const auto& a : answers)
         n += a.count.load() > 0 ? 1 : 0;
      return n;
   }

   // transactions in the unapplied transaction queue
   size_t queue_size() {
      return on_main_thread([this]() {
         return prod->get_unapplied_transactions({.limit = 0}, fc::time_point::maximum()).size;
      });
   }

   // pauses production at the next block and returns once the node has stopped building blocks
   void pause() {
      const block_num_type pause_block = on_main_thread([this]() {
         const block_num_type n = chain->chain().head().block_num() + 1;
         prod->pause_at_block({n});
         return n;
      });
      BOOST_REQUIRE(wait_until([&]() {
         return on_main_thread([this, pause_block]() {
            return chain->chain().head().block_num() == pause_block && !chain->chain().is_building_block();
         });
      }));
   }

   void resume() {
      on_main_thread([this]() {
         prod->resume();
         return true;
      });
   }
};

// Starts a producing node with a 1 MiB incoming queue and a small block net limit, runs push_phase on it, waits until
// every pushed transaction is answered and a few empty blocks follow, then checks that each transaction got exactly
// one answer and was either refused and never executed, or executed and included in a block.
template <typename PushPhase>
void run_queue_full_node(const std::vector<std::string>& extra_args, PushPhase&& push_phase) {
   fc::temp_directory  temp;
   appbase::scoped_app app;
   const std::string   temp_dir_str = temp.path().string();

   const private_key_type producer_key =
      eosio::testing::base_tester::get_private_key(config::system_account_name, "active");

   genesis_state genesis = eosio::testing::base_tester::default_genesis();
   genesis.initial_configuration.max_block_net_usage       = max_block_net_usage;
   genesis.initial_configuration.max_transaction_net_usage = max_block_net_usage / 2;
   const std::string genesis_file = (temp.path() / "genesis.json").string();
   fc::json::save_to_file(genesis, genesis_file);

   const std::string producer_provider =
      producer_key.get_public_key().to_string({}) + "=KEY:" + producer_key.to_string({});

   std::vector<std::string> args = {"test",
                                    "--data-dir", temp_dir_str,
                                    "--config-dir", temp_dir_str,
                                    "--genesis-json", genesis_file,
                                    "-p", "eosio", "-e",
                                    "--signature-provider", producer_provider,
                                    "--incoming-transaction-queue-size-mb", std::to_string(queue_size_mb),
                                    "--disable-subjective-p2p-billing=true"};
   args.insert(args.end(), extra_args.begin(), extra_args.end());
   std::vector<const char*> argv;
   for (const std::string& a : args)
      argv.push_back(a.c_str());

   // State the app thread's callbacks write. Declared before the app thread and on_exit, so that on every exit path
   // the app thread has joined before this goes out of scope; read here only after it has joined.
   std::optional<queue_full_node>     node;
   std::set<transaction_id_type>      trxs_in_blocks;
   uint32_t                           blocks_with_trxs = 0;
   std::atomic<uint32_t>              head_num{0};
   std::atomic<uint32_t>              empty_run{0};
   boost::signals2::scoped_connection accepted;

   std::promise<std::tuple<producer_plugin*, chain_plugin*>> plugin_promise;
   std::future<std::tuple<producer_plugin*, chain_plugin*>>  plugin_fut = plugin_promise.get_future();
   std::thread app_thread([&]() {
      try {
         app->initialize<chain_plugin, producer_plugin>(argv.size(), (char**)argv.data());
         app->startup();
         plugin_promise.set_value({app->find_plugin<producer_plugin>(), app->find_plugin<chain_plugin>()});
         app->exec();
         return;
      }
      FC_LOG_AND_DROP()
      BOOST_CHECK(!"app threw exception see logged error");
   });
   auto on_exit = fc::make_scoped_exit([&]() {
      app->quit();
      if (app_thread.joinable())
         app_thread.join();
   });

   BOOST_REQUIRE(plugin_fut.wait_for(wait_timeout) == std::future_status::ready);
   auto [prod_plug, chain_plug] = plugin_fut.get();
   node.emplace(app, prod_plug, chain_plug, producer_key);
   accepted = chain_plug->chain().accepted_block().connect([&](const block_signal_params& t) {
      const auto& [block, id] = t;
      for (const transaction_receipt& receipt : block->transactions)
         trxs_in_blocks.insert(std::get<packed_transaction>(receipt.trx).id());
      blocks_with_trxs += block->transactions.empty() ? 0 : 1;
      empty_run = block->transactions.empty() ? empty_run + 1 : 0;
      head_num  = block->block_num();
   });
   BOOST_REQUIRE(wait_until([&]() { return head_num >= warmup_blocks; }));

   push_phase(*node);

   BOOST_REQUIRE(wait_until([&]() { return node->count_answered() == node->answers.size(); }));
   const uint32_t answered_at = head_num;
   BOOST_REQUIRE(wait_until(
      [&]() { return head_num > answered_at + trailing_empty_blocks && empty_run >= trailing_empty_blocks; }));
   BOOST_TEST(node->queue_size() == 0u);

   app->quit();
   app_thread.join();

   BOOST_TEST_MESSAGE("pushed " << node->answers.size() << ", refused " << node->count_refused()
                                << ", blocks with transactions " << blocks_with_trxs);
   BOOST_TEST(node->count_refused() > 0u);
   BOOST_TEST(blocks_with_trxs > 1u); // the block net limit spread the accepted transactions over several blocks
   for (size_t i = 0; i < node->answers.size(); ++i) {
      const trx_answers& a = node->answers[i];
      BOOST_TEST_CONTEXT("trx " << i << " " << a.error) {
         BOOST_TEST(a.count.load() == 1u);
         BOOST_TEST(a.refused.load() != a.executed.load());
         BOOST_TEST(trxs_in_blocks.count(a.id) == (a.executed.load() ? 1u : 0u));
      }
   }
}

} // namespace

BOOST_AUTO_TEST_SUITE(incoming_trx_queue_full)

// No block is being built: the node has stopped at a block, the state an aborted block leaves when the node then
// waits. Each transaction is queued until the queue is full and refused after.
BOOST_AUTO_TEST_CASE(refused_while_not_building_block) {
   run_queue_full_node({}, [](queue_full_node& node) {
      node.pause();

      const size_t batch = node.twice_queue_capacity();
      node.push(batch);
      BOOST_REQUIRE(wait_until([&]() { return node.count_answered() + node.queue_size() >= batch; }));
      std::this_thread::sleep_for(200ms); // let any straggler land before the exact checks

      const size_t refused = node.count_refused();
      BOOST_TEST(refused > 0u);
      BOOST_TEST(node.count_answered() == refused);     // nothing executes while no block is being built
      BOOST_TEST(node.queue_size() == batch - refused); // a refused transaction is not left in the queue

      node.resume();
   });
}

// Blocks are being built and are full: with the block-exhausted thresholds at 0 a full block does not end early, so
// every transaction after it is re-queued as exhausted until the queue is full and refused after.
BOOST_AUTO_TEST_CASE(refused_requeue_of_exhausted_trx) {
   run_queue_full_node({"--max-block-net-usage-threshold-bytes", "0", "--max-block-cpu-usage-threshold-us", "0",
                        "--chain-threads", "1"},
                       [](queue_full_node& node) {
      // the main thread is held until every key recovery is done, so all the transactions reach it at once
      node.with_main_thread_held([&node]() {
         const size_t batch = node.twice_queue_capacity();
         node.push(batch);
         node.wait_for_chain_thread_pool();
         BOOST_TEST(node.count_answered() == 0u);
      });
   });
}

BOOST_AUTO_TEST_SUITE_END()
