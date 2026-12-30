(defpackage #:miser-fiber
  (:use)
  (:export
   #:fiber
   #:fiberp
   #:*default-fiber-stack-size*
   #:current-fiber
   #:make-fiber
   #:make-main-fiber
   #:with-fiber-thread
   #:with-fiber
   #:release-fiber
   #:fiber-name
   #:fiber-thread
   #:fiber-return-fiber
   #:fiber-state
   #:fiber-alive-p
   #:fiber-main-p
   #:fiber-released-p
   #:switch-fiber
   #:resume-fiber
   #:yield-fiber
   #:join-fiber
   #:interrupt-fiber
   #:with-fiber-pinned
   #:fiber-pinned-p
   #:fiber-pin-count
   #:fiber-migrate
   #:fiber-error
   #:fiber-error-fiber
   #:dead-fiber-error
   #:pinned-fiber-error
   #:pinned-fiber-error-depth
   #:fiber-thread-mismatch-error
   #:fiber-thread-mismatch-error-role
   #:fiber-state-error
   #:fiber-state-error-state
   #:fiber-state-error-expected
   #:no-current-fiber-error
   #:no-current-fiber-error-operation
   #:current-fiber-error
   #:current-fiber-error-operation
   #:fiber-callback-error
   #:fiber-storage-error
   #:fiber-return-error
   #:fiber-return-error-target
   #:fiber-return-error-condition
   ;; Local heaps
   #:heap
   #:heap-p
   #:*default-heap-gc-threshold*
   #:make-heap
   #:release-heap
   #:heap-name
   #:heap-fiber
   #:fiber-heap
   #:heap-alive-p
   #:current-heap
   #:object-heap
   #:with-heap
   #:without-heap
   #:heap-gc
   #:heap-gc-threshold
   #:heap-hard-limit
   #:heap-bytes-held
   #:heap-bytes-allocated
   #:heap-bytes-live
   #:heap-bytes-since-gc
   #:heap-gc-count
   #:heap-gc-run-time
   #:heap-share-count
   #:heap-bytes-shared
   #:copy-for-transfer
   #:globalize
   #:make-shared-binary
   #:shared-binary-p
   #:send-message
   #:receive-message
   #:heap-mailbox-count
   #:heap-error
   #:heap-error-heap
   #:dead-heap-error
   #:heap-in-use-error
   #:heap-not-current-error
   #:no-current-heap-error
   #:no-current-heap-error-operation
   #:local-heap-exhausted-error
   #:local-heap-exhausted-error-heap
   #:local-heap-exhausted-error-bytes)
  (:documentation
   "Miser's fibers: cooperatively scheduled stacks that a thread switches between.
A fiber has its own special bindings above those of the thread that runs it.

It can also have a local heap, in which it allocates. A local heap is collected
without stopping other threads, and released as a whole."))

;; The module's tape loads MISER-THREAD first, which fibers use for thread
;; identity, migration, and abort propagation. Only the tape does, since the
;; host loads this file for its package alone.
(eval-when (:load-toplevel)
  (require "miser-thread"))
