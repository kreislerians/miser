;;;; A library with a global cache, used in a local heap unchanged
;;;;
;;;; Run with: miser examples/local-heaps/sharing.lisp
;;;;
;;;; Heaps that may not refer to each other are simple to collect and hard to
;;;; program: every library that memoizes, interns, logs, or registers
;;;; something stores a fresh object in a global one, and under a strict rule
;;;; each of those stores is an error that its caller has to work around.
;;;;
;;;; Miser's barrier shares the stored object instead, where it is. The
;;;; "library" below knows nothing of heaps. It keeps a global table of parsed
;;;; templates, a global log, and a class with a cache in a slot. A request
;;;; uses all three from a local heap. What the library kept is still there,
;;;; and the same object, once the heap is gone; the megabytes of working data
;;;; that the request did not store anywhere went back with the heap.

(eval-when (:compile-toplevel :load-toplevel :execute)
  (require "miser-fiber"))

;;; The library.

(defvar *templates* (make-hash-table :test 'equal))
(defvar *log* '())

(defclass renderer ()
  ((last-output :initform nil :accessor last-output)))

(defun split (string)
  (loop :with start := 0
        :for end := (position #\Space string :start start)
        :collect (subseq string start end)
        :while end
        :do (setq start (1+ end))))

(defun template (source)
  "Return the parsed form of SOURCE, parsing it the first time."
  (or (gethash source *templates*)
      (setf (gethash source *templates*) (split source))))

(defgeneric render (renderer source bindings))

(defmethod render ((renderer renderer) source bindings)
  (push (list ':render source) *log*)
  (setf (last-output renderer)
        (format nil "~{~A~^ ~}"
                (mapcar (lambda (word) (or (cdr (assoc word bindings :test #'string=)) word))
                        (template source)))))

;;; The program.

(defvar *renderer* (make-instance 'renderer))

(defun request (name)
  "Render a greeting for NAME, after a megabyte of other work."
  (let ((scratch (loop :repeat 20000 :collect (make-string 32 :initial-element #\.))))
    (render *renderer* "hello NAME from a local heap, after COUNT strings"
            (list (cons "NAME" name)
                  (cons "COUNT" (length scratch))))))

(let ((heap (miser-fiber:make-heap :name "request"))
      (parsed nil))
  (miser-fiber:with-heap (heap)
    (request "world")
    ;; The parsed template was made in the heap, and the table shared it.
    (setq parsed (template "hello NAME from a local heap, after COUNT strings"))
    (format t "In the heap:  ~S~%" (last-output *renderer*))
    (format t "  heap of the template ~S, of a fresh list ~S~%"
            (miser-fiber:object-heap parsed)
            (miser-fiber:object-heap (list 1 2 3))))
  (format t "  the heap allocated ~D KB and shared ~D bytes in ~D stores~%"
          (round (miser-fiber:heap-bytes-allocated heap) 1000)
          (miser-fiber:heap-bytes-shared heap)
          (miser-fiber:heap-share-count heap))
  (miser-fiber:release-heap heap)
  (miser-ext:gc :full t)
  (format t "After release: ~S~%" (last-output *renderer*))
  (format t "  the log: ~S~%" *log*)
  (format t "  the same template object: ~S~%"
          (eq parsed (template "hello NAME from a local heap, after COUNT strings"))))
