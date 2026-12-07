// thread_local destructors for libnode.dll on OS/2.
//
// GCC on OS/2 implements thread_local with emulated TLS (emutls), and
// libstdc++'s generic __cxa_thread_atexit runs thread_local destructors from
// a kLIBC TLS slot destructor. kLIBC can run emutls' own slot destructor,
// which frees the thread's thread_local storage, first: the destructors then
// work on freed memory, and node crashed when a worker thread exited
// (__libc_threadTermination -> __cxa_thread_atexit's handler -> SIGSEGV).
//
// This replaces __cxa_thread_atexit for libnode.dll (libstdc++ is linked
// statically, so its version is not pulled in). Each thread's destructor
// list is kept in a pthread key instead. node's and V8's threads are
// pthreads, and pthread runs key destructors when the thread function
// returns, before _endthread() and kLIBC's TLS cleanup, so the thread_local
// objects are still valid. The main thread's list runs from atexit(), before
// the DLL's static destructors (which are registered earlier), as the C++
// standard requires.

#include <pthread.h>
#include <stdlib.h>

namespace {

struct Entry {
  void (*dtor)(void*);
  void* obj;
  Entry* next;
};

pthread_key_t key;
pthread_once_t key_once = PTHREAD_ONCE_INIT;
pthread_once_t main_exit_once = PTHREAD_ONCE_INIT;
// Static initialisers of the DLL run on the main thread.
const pthread_t main_thread = pthread_self();

void RunList(Entry* e) {
  while (e != nullptr) {
    Entry* next = e->next;
    e->dtor(e->obj);
    free(e);
    e = next;
  }
}

// Runs the calling thread's destructors, including any registered by those
// destructors themselves, latest first.
void RunCurrentThread() {
  Entry* e;
  while ((e = static_cast<Entry*>(pthread_getspecific(key))) != nullptr) {
    pthread_setspecific(key, nullptr);
    RunList(e);
  }
}

// pthread key destructor: called at thread exit with the list head (the key's
// value is already cleared). pthread calls it again if destructors register
// new entries.
void KeyDestructor(void* head) { RunList(static_cast<Entry*>(head)); }

void CreateKey() {
  if (pthread_key_create(&key, KeyDestructor) != 0) abort();
}

void RegisterMainThreadExit() { atexit(RunCurrentThread); }

}  // namespace

extern "C" int __cxa_thread_atexit(void (*dtor)(void*), void* obj,
                                   void* /* dso_handle */) {
  pthread_once(&key_once, CreateKey);
  Entry* e = static_cast<Entry*>(malloc(sizeof(Entry)));
  if (e == nullptr) return -1;
  e->dtor = dtor;
  e->obj = obj;
  e->next = static_cast<Entry*>(pthread_getspecific(key));
  if (pthread_setspecific(key, e) != 0) {
    free(e);
    return -1;
  }
  if (pthread_equal(pthread_self(), main_thread))
    pthread_once(&main_exit_once, RegisterMainThreadExit);
  return 0;
}
