(defpackage #:miser-internal/threads/heaps
  (:use #:cl #:miser-internal/kernel/primitives)
  (:import-from #:miser-internal/compiler/target #:*heap-failures*)
  (:import-from #:miser-internal/kernel/heaps #:*local-heaps* #:with-global-heap)
  (:import-from #:miser-internal/kernel/defstruct #:find-layout)
  (:import-from #:miser-internal/kernel/hash-tables #:%drop-index)
  (:import-from #:miser-internal/kernel/traps #:set-trap-handler #:%heap-exhausted)
  (:import-from #:miser-internal/kernel/widetags
                #:+widetag-structure-instance+ #:+widetag-standard-instance+)
  (:import-from #:miser-ext #:defglobal #:hash-table-weakness #:hash-table-synchronized-p)
  (:import-from #:miser-thread #:mutex #:recursive-lock #:waitqueue #:semaphore)
  (:import-from #:miser-fiber
                #:heap #:heap-p #:*default-heap-gc-threshold* #:make-heap #:release-heap
                #:heap-name #:heap-fiber #:heap-alive-p #:current-heap #:object-heap
                #:with-heap #:without-heap #:heap-gc
                #:heap-gc-threshold #:heap-hard-limit #:heap-bytes-held
                #:heap-bytes-allocated #:heap-bytes-live #:heap-bytes-since-gc
                #:heap-gc-count #:heap-gc-run-time #:heap-share-count #:heap-bytes-shared
                #:copy-for-transfer #:globalize #:make-shared-binary #:shared-binary-p
                #:send-message #:receive-message #:heap-mailbox-count
                #:heap-error #:heap-error-heap #:dead-heap-error #:heap-in-use-error
                #:heap-not-current-error #:no-current-heap-error
                #:no-current-heap-error-operation
                #:local-heap-exhausted-error #:local-heap-exhausted-error-heap
                #:local-heap-exhausted-error-bytes)
  (:export #:%send)
  (:documentation
   "Local heaps, built on the VM's HEAP object (src/vm/heap.c).

The VM shares an object of a local heap before a stack or an object outside
of the heap can refer to it, so nothing here can make a reference dangle.
What this file adds is how to copy an object for another heap, and
messages, which the VM copies into the mailbox of a heap and out of it."))

(in-package #:miser-internal/threads/heaps)

(defvar *default-heap-gc-threshold* (* 1024 1024)
  "How many bytes a heap allocates between its collections, unless MAKE-HEAP
is told otherwise.")

(defstruct (heap (:constructor %make-heap (vm name))
                 (:predicate heap-p)
                 (:copier nil)
                 (:print-object %print-heap))
  "A local heap: memory that is allocated, collected, and released by itself."
  ;; The VM's object, whose DATA is this structure.
  (vm nil :read-only t)
  (name nil :read-only t)
  (fiber nil)
  ;; The VM heap that holds the messages sent and not received, which the
  ;; first to send one sets with CAS, or NIL.
  (mailbox nil))

(defconstant +heap-mailbox+ 5
  "The word of a heap that holds its mailbox.")

(%set-documentation 'heap-p 'function (%cold-string "True if OBJECT is a local heap."))
(%set-documentation 'heap-name 'function
                    (%cold-string "Return the name of INSTANCE, a heap, or NIL."))
(%set-documentation 'heap-fiber 'function
                    (%cold-string "Return the fiber that INSTANCE, a heap, was made for, or NIL."))

;;;; Conditions

(define-condition heap-error (error)
  ((heap :initarg :heap :initform nil :reader heap-error-heap))
  (:documentation "An error that concerns a local heap."))

(define-condition dead-heap-error (heap-error) ()
  (:report (lambda (condition stream)
             (format stream "~S was released." (heap-error-heap condition))))
  (:documentation "Signaled by an operation on a heap that was released."))

(define-condition heap-in-use-error (heap-error) ()
  (:report (lambda (condition stream)
             (format stream "~S is in use." (heap-error-heap condition))))
  (:documentation "Signaled when another stack is using a heap: it has entered
WITH-HEAP and not left it, or still refers to objects that are local to the
heap. Also signaled when the heap to be released is one that a form of the
current stack will return to."))

(define-condition heap-not-current-error (heap-error) ()
  (:report (lambda (condition stream)
             (format stream "~S is not the current heap." (heap-error-heap condition))))
  (:documentation "Signaled by RECEIVE-MESSAGE for a heap other than the current one."))

(define-condition no-current-heap-error (heap-error)
  ((operation :initarg :operation :initform nil :reader no-current-heap-error-operation))
  (:report (lambda (condition stream)
             (format stream "~@[~S needs a local heap, but ~]the global heap is current."
                     (no-current-heap-error-operation condition))))
  (:documentation "Signaled by an operation on the current local heap if there is none."))

(define-condition local-heap-exhausted-error (storage-condition)
  ((heap :initarg :heap :reader local-heap-exhausted-error-heap)
   (bytes :initarg :bytes :reader local-heap-exhausted-error-bytes))
  (:report (lambda (condition stream)
             (format stream "~S is exhausted allocating ~D bytes."
                     (local-heap-exhausted-error-heap condition)
                     (local-heap-exhausted-error-bytes condition))))
  (:documentation "Signaled when a local heap would exceed its HEAP-HARD-LIMIT, or
when no more memory can be had for it."))

(%set-documentation 'heap-error-heap 'function
                    (%cold-string "Return the heap that OBJECT, a HEAP-ERROR, concerns, or NIL."))
(%set-documentation 'no-current-heap-error-operation 'function
                    (%cold-string "Return the name of the function that signaled OBJECT, a NO-CURRENT-HEAP-ERROR."))
(%set-documentation 'local-heap-exhausted-error-heap 'function
                    (%cold-string "Return the heap that is full, for OBJECT, a LOCAL-HEAP-EXHAUSTED-ERROR."))
(%set-documentation 'local-heap-exhausted-error-bytes 'function
                    (%cold-string "Return how many bytes were asked for, for OBJECT, a LOCAL-HEAP-EXHAUSTED-ERROR."))

;;;; The current heap

(defun %heap-of-vm (vm)
  "Return the heap whose VM object is VM, or NIL if VM is NIL."
  (let ((heap (and vm (%object-ref vm ':heap ':data))))
    (and (heap-p heap) heap)))

(defun current-heap ()
  "Return the local heap in which the current stack allocates, or NIL if it
allocates in the global heap."
  (%heap-of-vm (%primitive 'current-heap)))

(defun object-heap (object)
  "Return the heap that OBJECT is local to, or NIL if it is global, shared, or
immediate."
  (%heap-of-vm (%primitive 'object-heap object)))

(defun %check (heap result)
  "Return RESULT, of a primitive applied to HEAP, unless it says why it failed."
  (cond ((integerp result)
         (error (case (nth (- -1 result) *heap-failures*)
                  (:in-use 'heap-in-use-error)
                  (t 'dead-heap-error))
                :heap heap))
        (t result)))

(defmacro with-heap ((heap) &body body)
  "Evaluate BODY with HEAP as the current heap: what BODY allocates is local to
it. No other stack can use HEAP until BODY is left, even while BODY allocates
elsewhere or its fiber is suspended, nor afterwards for as long as the current
stack refers to objects that are local to HEAP."
  (let ((old (gensym "OLD")) (new (gensym "NEW")))
    ;; BODY is evaluated in place, not in a function: a variable that it
    ;; assigned would otherwise live in the outer heap. A switch that fails
    ;; changes nothing, so there is nothing to undo.
    `(let* ((,new ,heap)
            (,old (%primitive 'switch-heap (heap-vm ,new))))
       (unwind-protect (progn (%check ,new ,old) ,@body)
         (unless (integerp ,old)
           (%primitive 'leave-heap ,old))))))

(defmacro without-heap (&body body)
  "Evaluate BODY with the global heap as the current heap. The objects that BODY
makes are global, and the local objects that they are made from are shared, as
GLOBALIZE does."
  `(with-global-heap ,@body))

;;;; Heaps

(defun %statistic (heap index)
  (let ((statistics (%primitive 'local-heap-statistics (heap-vm heap))))
    (cond (statistics (svref statistics index))
          (t 0))))

(macrolet ((define-statistic (name index documentation)
             `(defun ,name (heap)
                ,documentation
                (%statistic heap ,index))))
  (define-statistic heap-bytes-allocated 0
    "Return how many bytes HEAP has allocated since it was made.")
  (define-statistic heap-bytes-live 1
    "Return how many bytes the last collection of HEAP left.")
  (define-statistic heap-bytes-since-gc 2
    "Return how many bytes HEAP has allocated since its last collection.")
  (define-statistic heap-bytes-held 3
    "Return the size in bytes of the memory that HEAP occupies.")
  (define-statistic heap-gc-count 4
    "Return how many times HEAP was collected.")
  (define-statistic heap-gc-run-time 5
    "Return how many microseconds the collections of HEAP took.")
  (define-statistic heap-share-count 6
    "Return how many times objects of HEAP were shared: stored in an object that
is not local to HEAP, or passed to another stack.")
  (define-statistic heap-bytes-shared 7
    "Return the size in bytes of the objects of HEAP that were shared, which
only a global collection frees.")
  (define-statistic heap-gc-threshold 8
    "Return how many bytes HEAP allocates at least between its collections, or 0
if only HEAP-GC collects it. A heap with more live data than that allocates as
much again first. SETF changes it.")
  (define-statistic heap-hard-limit 9
    "Return the size in bytes that HEAP does not exceed, or 0 if there is no
limit. SETF changes it."))

(defun %set-limits (heap &key (gc-threshold (heap-gc-threshold heap))
                           (hard-limit (heap-hard-limit heap)))
  (check-type gc-threshold (and fixnum (integer 0)))
  (check-type hard-limit (and fixnum (integer 0)))
  (unless (%primitive 'set-heap-limits (heap-vm heap) gc-threshold hard-limit)
    (error 'dead-heap-error :heap heap)))

(defun (setf heap-gc-threshold) (bytes heap)
  (%set-limits heap :gc-threshold bytes)
  bytes)

(defun (setf heap-hard-limit) (bytes heap)
  (%set-limits heap :hard-limit bytes)
  bytes)

(defun make-heap (&key name (gc-threshold *default-heap-gc-threshold*) (hard-limit 0))
  "Make a local heap and return it. See HEAP-GC-THRESHOLD and HEAP-HARD-LIMIT.
The heap lasts until RELEASE-HEAP, or until nothing refers to it or its
objects."
  (check-type gc-threshold (and fixnum (integer 0)))
  (check-type hard-limit (and fixnum (integer 0)))
  ;; From here on the runtime has a heap to choose where it allocates.
  (setq *local-heaps* t)
  (without-heap
    (let* ((vm (%primitive 'make-heap nil gc-threshold hard-limit))
           (heap (%make-heap vm (and name (copy-seq (string name))))))
      (%object-set vm ':heap ':data heap)
      heap)))

(defun heap-alive-p (heap)
  "True if HEAP was not released."
  (and (%primitive 'local-heap-statistics (heap-vm heap)) t))

(defun release-heap (heap)
  "Free the memory of HEAP, and return HEAP. Its shared objects, and the local
ones to which a stack still refers, remain valid and are global from then on.
If HEAP is current, the global heap becomes current. Releasing a heap twice
does nothing. Signal HEAP-IN-USE-ERROR if another stack has entered HEAP and
not left it, or if a form of the current stack will return to it."
  (%check heap (%primitive 'release-heap (heap-vm heap)))
  (let ((mailbox (heap-mailbox heap)))
    (when mailbox
      ;; A sender holds it for as long as a copy takes, and finds HEAP ended.
      (loop :for result := (%primitive 'release-heap mailbox)
            :while (and (integerp result) (eq (nth (- -1 result) *heap-failures*) ':in-use))
            :do (%primitive 'thread-yield))))
  heap)

(defun heap-gc (&optional (heap (current-heap)))
  "Collect the local objects of HEAP, without stopping other threads. Return
false if another stack refers to them, so that only that one can."
  (unless heap
    (error 'no-current-heap-error :operation 'heap-gc))
  (%check heap (%primitive 'collect-heap (heap-vm heap))))

(defun %print-heap (heap stream)
  (print-unreadable-object (heap stream :type t :identity t)
    (format stream "~@[~A ~]~:[released~;~:*~D bytes~]" (heap-name heap)
            (and (heap-alive-p heap) (heap-bytes-held heap)))))

;;;; Copies

(defun %copy-list (list copies)
  "Copy the conses of LIST up to the first that is not local or has been copied."
  (let* ((copy (cons nil nil))
         (last copy))
    (setf (gethash (%primitive 'address list) copies) copy)
    (loop
      (setf (car last) (%copy (car list) copies))
      (let ((rest (cdr list)))
        (unless (and (consp rest) (%primitive 'object-heap rest)
                     (not (gethash (%primitive 'address rest) copies)))
          (setf (cdr last) (%copy rest copies))
          (return copy))
        (setf (cdr last) (cons nil nil)
              last (cdr last)
              list rest
              (gethash (%primitive 'address list) copies) last)))))

(defun %copy-array (array copies)
  "Copy ARRAY, which is not a simple vector."
  (multiple-value-bind (base offset) (array-displacement array)
    (let ((fill-pointer (and (array-has-fill-pointer-p array) (fill-pointer array))))
      (flet ((make (&rest arguments)
               (setf (gethash (%primitive 'address array) copies)
                     (apply #'make-array (array-dimensions array)
                            :element-type (array-element-type array)
                            :adjustable (adjustable-array-p array)
                            :fill-pointer fill-pointer arguments))))
        (cond (base (make :displaced-to (%copy base copies) :displaced-index-offset offset))
              (t (let ((copy (make)))
                   (dotimes (i (array-total-size array) copy)
                     (setf (row-major-aref copy i)
                           (%copy (row-major-aref array i) copies))))))))))

(defun %copy-table (table copies)
  (let ((copy (make-hash-table :test (hash-table-test table) :size (hash-table-size table)
                               :rehash-size (hash-table-rehash-size table)
                               :rehash-threshold (hash-table-rehash-threshold table)
                               :synchronized (hash-table-synchronized-p table))))
    (setf (gethash (%primitive 'address table) copies) copy)
    (maphash (lambda (key value)
               (setf (gethash (%copy key copies) copy) (%copy value copies)))
             table)
    ;; The VM may copy the copy, to send it, and its keys with it.
    (%drop-index copy)
    copy))

(defun %copy-words (instance count copy copies)
  "Fill COPY, a new object of the type of INSTANCE, which has COUNT words after
its header."
  (setf (gethash (%primitive 'address instance) copies) copy)
  (dotimes (i count copy)
    (%object-set-x copy (1+ i) (%copy (%object-ref-x instance (1+ i)) copies))))

(defun %copy (object copies)
  "Return OBJECT, if it is not local to a heap, or a copy of it. COPIES maps the
addresses of the objects copied so far to their copies: if it referred to
those objects, they would be shared. An object that has an identity or a state
of its own is shared instead."
  (cond ((null (%primitive 'object-heap object)) object)
        ((gethash (%primitive 'address object) copies))
        ((consp object) (%copy-list object copies))
        ;; This makes a new number. If it shares a part with the old one, the
        ;; VM copies that, as it does whenever a number would escape.
        ((numberp object) (- (- object)))
        ((simple-vector-p object)
         (let ((copy (make-array (length object))))
           (setf (gethash (%primitive 'address object) copies) copy)
           (dotimes (i (length object) copy)
             (setf (svref copy i) (%copy (svref object i) copies)))))
        ((typep object '(simple-array * (*)))
         (setf (gethash (%primitive 'address object) copies) (copy-seq object)))
        ((arrayp object) (%copy-array object copies))
        ((symbolp object)
         (setf (gethash (%primitive 'address object) copies)
               (make-symbol (%copy (symbol-name object) copies))))
        ((and (hash-table-p object) (not (hash-table-weakness object)))
         (%copy-table object copies))
        ((typep object '(or function stream mutex recursive-lock waitqueue semaphore hash-table))
         (%primitive 'share-object object))
        ((= (%type-code object) +widetag-structure-instance+)
         (let ((slots (%header-info object)))
           (%copy-words object (1+ slots) (%allocate ':structure-instance slots) copies)))
        ((= (%type-code object) +widetag-standard-instance+)
         (%copy-words object 2 (%allocate ':standard-instance 0) copies))
        (t (%primitive 'share-object object))))

(defun copy-for-transfer (object)
  "Return a copy of OBJECT in the current heap, in which every local object that
OBJECT refers to, directly or indirectly, is copied too. Global and shared
objects are not copied. Neither is an object that has an identity or a state
of its own, such as a function, a stream, a mutex, or a weak hash table: it is
shared with everything it refers to, as GLOBALIZE does."
  (cond ((%primitive 'object-heap object)
         ;; If another thread ends a heap meanwhile, the copy refers to the
         ;; objects that it had yet to reach, which are global now, and so
         ;; perhaps to one that it has a copy of as well.
         (loop
           (let* ((taken (%primitive 'heaps-taken))
                  (copy (%copy object (make-hash-table))))
             (when (eql taken (%primitive 'heaps-taken))
               (return copy)))))
        (t object)))

(defun globalize (object)
  "Share OBJECT and every local object that it refers to, directly or
indirectly, and return OBJECT. Anything may refer to a shared object, and only
a global collection frees it. Storing OBJECT in a global object, or passing it
to another stack, does this anyway."
  (%primitive 'share-object object))

(defun make-shared-binary (contents &key (element-type '(unsigned-byte 8)))
  "Return a new vector of ELEMENT-TYPE in the global heap, with the elements of
the sequence CONTENTS or, if that is an integer, of that length."
  (without-heap
    (cond ((integerp contents) (make-array contents :element-type element-type))
          (t (make-array (length contents) :element-type element-type
                                           :initial-contents contents)))))

(defun shared-binary-p (object)
  "True if OBJECT is a specialized vector that is global or shared."
  (and (typep object '(simple-array * (*)))
       (not (simple-vector-p object))
       (null (%primitive 'object-heap object))))

;;;; Messages

(defglobal *uncopied-layouts*
  (map 'vector (lambda (name) (find-layout name t))
       '(hash-table stream mutex recursive-lock waitqueue semaphore))
  "The layouts of the structures that the VM leaves to %COPY, which shares
them, or copies a hash table by its keys.")

(defun %mailbox (heap)
  "Return the VM heap that holds the messages of HEAP, making it for the first."
  (or (heap-mailbox heap)
      (let ((new (%primitive 'make-heap t nil 0)))
        (cond ((null (%primitive 'compare-and-swap heap +heap-mailbox+ nil new))
               new)
              (t (%primitive 'release-heap new)
                 (heap-mailbox heap))))))

(defun %send (heap object)
  "Send a copy of OBJECT to HEAP."
  (let ((vm (heap-vm heap))
        (mailbox (%mailbox heap)))
    ;; The VM copies conses, numbers, vectors, arrays, uninterned symbols, and
    ;; structures. It cannot tell which other objects have an identity or a
    ;; state of their own, and leaves a message with an instance of a class or
    ;; of one of *UNCOPIED-LAYOUTS* to %COPY, whose copy has only objects that
    ;; it can copy word for word.
    (flet ((send (object refuse)
             (let ((result (%primitive 'send-message vm mailbox object refuse)))
               (when (and (integerp result) (not (minusp result)))
                 (error 'local-heap-exhausted-error :heap heap :bytes result))
               (%check heap result))))
      (or (send object *uncopied-layouts*)
          (send (copy-for-transfer object) nil)))
    (values)))

(defun heap-mailbox-count (heap)
  "Return how many messages to HEAP wait to be received."
  (let ((mailbox (heap-mailbox heap)))
    (cond (mailbox (%primitive 'message-count mailbox))
          (t 0))))

(defun receive-message (&key (heap (current-heap)))
  "Return the oldest message sent to HEAP, the current heap, and T; or NIL and
NIL if there is none. The message is local to HEAP."
  (cond ((null heap)
         (error 'no-current-heap-error :operation 'receive-message))
        ((not (eq heap (current-heap)))
         (error 'heap-not-current-error :heap heap)))
  (let ((mailbox (heap-mailbox heap)))
    (cond ((null mailbox) (values nil nil))
          (t (let ((message (%primitive 'receive-message mailbox)))
               (cond ((%unboundp message) (values nil nil))
                     (t (values message t))))))))

;;;; Traps

(defun %exhausted (bytes)
  "Signal that the heap cannot allocate BYTES bytes."
  ;; A local heap that is full has no room for the condition either.
  (let ((old (%primitive 'current-heap)))
    (with-global-heap
      (cond (old (error 'local-heap-exhausted-error :heap (%heap-of-vm old) :bytes bytes))
            (t (%heap-exhausted bytes))))))

(set-trap-handler 'heap-exhausted '%exhausted)
