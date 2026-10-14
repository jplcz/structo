;;; kif-mode.el --- Major mode for kif (kobj interface language) files  -*- lexical-binding: t; -*-

;; Version: 0.1.0
;; Package-Requires: ((emacs "26.1"))
;; Keywords: languages
;; SPDX-License-Identifier: BSD-2-Clause

;;; Commentary:

;; Syntax highlighting, '#' comments and 2-space brace indentation for .kif files
;; (see docs/kif-language.md).  header { } / code { } verbatim blocks are only
;; highlighted as plain text blocks; use `kif-mode-verbatim-face' to adjust.
;;
;; Install: (add-to-list 'load-path "/path/to/kif/kif-editor/emacs") (require 'kif-mode)

;;; Code:

(defgroup kif nil "Major mode for kif files." :group 'languages)

(defcustom kif-indent-offset 2 "Indentation width inside braces." :type 'integer :group 'kif)

(defface kif-mode-verbatim-face '((t :inherit font-lock-string-face))
  "Face for the body of header/code verbatim blocks." :group 'kif)

(defconst kif--keywords
  '("interface" "method" "default" "foreign" "header" "code" "cxx_only" "self" "softc" "errno" "version"
    "driver" "implements" "static" "class" "import" "include" "namespace" "register" "block" "generic"))

(defconst kif--storage
  '("ptr" "cptr" "fn" "span" "result" "cresult" "ref" "str" "const" "struct" "union" "enum"))

(defconst kif--types
  '("void" "bool" "int" "i8" "i16" "i32" "i64" "u8" "u16" "u32" "u64" "usize" "isize" "cstr"))

(defconst kif--ident "[a-z][a-z0-9_]*")

(defvar kif-mode-font-lock-keywords
  `(;; verbatim blocks first so nothing else colours their body
    ("^[ \t]*\\(?:header\\|code\\)[ \t]*{[ \t]*\n\\(\\(?:.*\n\\)*?\\)}[ \t]*$"
     (1 'kif-mode-verbatim-face t))
    (,(concat "\\_<interface\\_>[ \t]+\\(" kif--ident "\\)") 1 font-lock-type-face)
    (,(concat "\\_<foreign[ \t]+class\\_>[ \t]+\\(" kif--ident "\\)") 1 font-lock-type-face)
    (,(concat "\\_<method\\_>[ \t]+\\(" kif--ident "\\)") 1 font-lock-function-name-face)
    ("\\_<default\\_>[ \t]+\\([A-Za-z_][A-Za-z0-9_]*\\)" 1 font-lock-function-name-face)
    (,(concat "\\_<\\(" kif--ident "\\)[ \t]*:\\(?:[^:]\\|$\\)") 1 font-lock-variable-name-face)
    (,(regexp-opt kif--keywords 'symbols) . font-lock-keyword-face)
    (,(regexp-opt kif--storage 'symbols) . font-lock-keyword-face)
    (,(regexp-opt kif--types 'symbols) . font-lock-type-face)
    ("->\\|::" . font-lock-builtin-face))
  "Font-lock rules for `kif-mode'.")

(defvar kif-mode-syntax-table
  (let ((st (make-syntax-table)))
    (modify-syntax-entry ?# "<" st)
    (modify-syntax-entry ?\n ">" st)
    (modify-syntax-entry ?_ "_" st)
    (modify-syntax-entry ?\" "\"" st)
    (modify-syntax-entry ?< "(>" st)
    (modify-syntax-entry ?> ")<" st)
    st)
  "Syntax table for `kif-mode'.")

(defun kif-indent-line ()
  "Indent the current line by brace depth."
  (interactive)
  (let ((depth (save-excursion
                 (back-to-indentation)
                 (let ((d (car (syntax-ppss))))
                   (if (looking-at-p "}") (max 0 (1- d)) d)))))
    (indent-line-to (* depth kif-indent-offset))))

;;;###autoload
(define-derived-mode kif-mode prog-mode "kif"
  "Major mode for editing kif (kobj interface language) files."
  :syntax-table kif-mode-syntax-table
  (setq-local comment-start "# ")
  (setq-local comment-end "")
  (setq-local indent-line-function #'kif-indent-line)
  (setq-local font-lock-defaults '(kif-mode-font-lock-keywords nil nil nil nil
                                   (font-lock-multiline . t))))

;;;###autoload
(add-to-list 'auto-mode-alist '("\\.kif\\'" . kif-mode))

(provide 'kif-mode)
;;; kif-mode.el ends here
