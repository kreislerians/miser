(defpackage #:miser-internal/kernel/heaps
  (:use #:cl #:miser-internal/kernel/primitives)
  (:import-from #:miser-ext #:defglobal)
  (:export #:*local-heaps* #:with-global-heap #:with-heap-of)
  (:documentation
   "Which heap the runtime allocates in. A program that runs in a local heap
(src/threads/heaps.lisp) can change a global structure, such as a package.
A local object stored there is shared where it is, and takes up memory of
its heap until a major collection finds it dead. For a cache entry, a
record or a definition that does not matter. The runtime chooses the heap
in two cases. One is where it allocates as much as the structure is large,
to grow or rebuild it: the vectors of a hash table, an adjustable array or
a string builder, the lists of finalizers and timeouts. The other is where
what it makes belongs to every thread and is made under a global lock that
only the runtime's own objects pass through, or holds a resource of the
operating system: interned symbols, streams on descriptors, and the records
of fibers and threads."))

(in-package #:miser-internal/kernel/heaps)

(defglobal *local-heaps* nil
  "True once a local heap has been made. Until then every stack allocates in
the global heap, and there is nothing to choose.")

(defmacro with-global-heap (&body body)
  "Evaluate BODY allocating in the global heap. The stack goes on holding the
heap it allocated in, so no other stack can use that meanwhile. BODY is
expanded twice, so keep it short."
  (let ((heap (gensym "HEAP")))
    `(cond ((not *local-heaps*) ,@body)
           ;; Nothing between the switch and the UNWIND-PROTECT can be
           ;; interrupted.
           (t (let ((,heap (%primitive 'switch-heap nil)))
                (unwind-protect (progn ,@body)
                  (when ,heap
                    (%primitive 'leave-heap ,heap))))))))

(defmacro with-heap-of ((object) &body body)
  "Evaluate BODY allocating in the heap that OBJECT is local to, or in the
global heap if it is global or shared, or the heap cannot be entered. BODY is
expanded twice, so keep it short."
  (let ((heap (gensym "HEAP"))
        (of (gensym "OF")))
    `(let ((,of ,object))
       ;; Most often the stack allocates in that heap already.
       (cond ((or (not *local-heaps*)
                  (eq (%primitive 'object-heap ,of) (%primitive 'current-heap)))
              ,@body)
             (t (let ((,heap (let ((,heap (%primitive 'switch-heap
                                                      (%primitive 'object-heap ,of))))
                               (cond ((integerp ,heap) (%primitive 'switch-heap nil))
                                     (t ,heap)))))
                  (unwind-protect (progn ,@body)
                    (%primitive 'leave-heap ,heap))))))))
