"""Keep the original eight burst/tenure/cleanup contracts on byte-level clients.

The former fake counted requests instead of bytes. Admission now intentionally
requires complete headers, so use the common byte seam and send the next request
after each response (the pinned parser clears pipelined RX data).
"""
from test_http_lifecycle_runtime import run_cases, post, extract, source

support = post[:post.index('int main(')]
cases = r'''
int main(int argc, char** argv) {
  assert(argc == 2); const int test = std::stoi(argv[1]);
  BoundedWebServer s(80);
  s.handler = [&]() { if (s.canPreserveCurrentClient()) s.preserveCurrentClient(); };
  if (test == 0) {
    auto a = enqueue(s, 1, get); s.handleClient();
    auto b = enqueue(s, 2, get);
    for (int i = 0; i < 3; ++i) { feed(a, get); tick(s); }
    assert(!a->open && s.dispatched.size() == 5);
    assert(s.dispatched[1] == b->id); // Stronger: waiting client precedes burst end.
  }
  if (test == 1) {
    now = 10; auto a = enqueue(s, 1, get); s.handleClient();
    now += 200; feed(a, get); s.handleClient(); assert(a->open);
    now += 60; feed(a, get); s.handleClient(); assert(!a->open);
    assert(s.dispatched.size() == 2); // Expired input never enters parser.
  }
  if (test == 2) {
    now = UINT32_MAX - 100; auto a = enqueue(s, 1, get); s.handleClient();
    now += 249; assert(s.canPreserveCurrentClient()); now += 1; assert(!s.canPreserveCurrentClient());
    s.handleClient(); assert(!a->open);
  }
  if (test == 3) {
    auto a = enqueue(s, 1, get); s.handleClient(); assert(a->open);
    now = 249; s.handleClient(); assert(a->open);
    now = 250; s.handleClient(); assert(!a->open);
  }
  if (test == 4) {
    auto a = enqueue(s, 1, get); s.handleClient();
    for (int i = 0; i < 3; ++i) { feed(a, get); s.handleClient(); }
    now += 1000; auto b = enqueue(s, 2, get); s.handleClient();
    assert(!a->open && b->open && s.canPreserveCurrentClient());
    feed(b, get); s.handleClient(); assert(b->open && s.dispatched.back() == 2);
  }
  if (test == 5) {
    auto a = enqueue(s, 1, get); s.handleClient(); a->open = false; s.handleClient();
    auto b = enqueue(s, 2); s.handleClient();
    now += 349; s.handleClient(); assert(b->open);
    now += 1; s.handleClient(); assert(!b->open);
  }
  if (test == 6) {
    auto a = enqueue(s, 1, get); s.parseOk = false;
    s._currentRaw = std::make_unique<int>(7); s._currentUpload = std::make_unique<int>(8);
    s.handleClient(); assert(!a->open && s.dispatched.empty());
    assert(!s._currentRaw && !s._currentUpload);
    auto b = enqueue(s, 2, get); s.parseOk = true; s.handler = []() {}; s.handleClient();
    assert(!b->open && s.dispatched.size() == 1);
  }
  if (test == 7) {
    auto a = enqueue(s, 1, get); s._chain = std::make_unique<Chain>(); s.handleClient();
    for (int i = 0; i < 3; ++i) { feed(a, get); s.handleClient(); }
    assert(!a->open && a->timeout == 350 && s.dispatched.size() == 4);
  }
}
'''
run_cases(support + cases, 8)
chunk = extract(source, 'void LocalNetworkApi::sendWebUiChunk()')
assert '!server_.canPreserveCurrentClient()' in chunk
assert 'max=40' not in chunk
print('PASS 8 production HTTP keepalive contracts: burst cap, absolute tenure, wrap, idle, reset, fresh timeout, cleanup, middleware; chunk headers')
