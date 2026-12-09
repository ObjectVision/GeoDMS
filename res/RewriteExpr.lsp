/* Rules in slisp notation for the rewriting of expr slisps of treeitems.

   Syntax: 

   rewrite-rule-list ::= ( rewrite-rules )
   rewrite-rules     ::= rewrite-rules rewrite-rule | rewrite-rule
   rewrite-rule      ::= [pattern resolvent]
   pattern           ::=  slisp-expr
   resolvent         ::=  slisp-expr
   slisp-expr        ::= SYMBOL | NUMBER | _VAR | ( slisp-exprs ) | [slisp-expr slisp-expr]
   slisp-exprs       ::= slisp-expr slisp-exprs | NIL

   Notational conventions:

   _X: Value Attribute
   _P: Partitioner
   _s: Partition restriction

   A number in this file is read as a float64 atom. In an expression, a float literal such as
   1.0 is also a float64 atom, so a pattern with a bare number matches it, but an integer
   literal such as 1 arrives as (uint32 n) around a uint64 atom, which no number in this file
   matches: (uint32 1) in a pattern only matches a (uint32 1) that another rule's resolvent
   produced.

   A rule replaces an expression whatever its arguments are. It must give the same values,
   nulls, domain and values unit as the expression it replaces for every argument for which
   that expression is valid; an identity that holds only for some values (a key without
   duplicates, a nonzero divisor) is not a rewrite rule.

*/
(

/*********** Const function    *********/

[(value _P _VU)                  (convert _P _VU)]
/* the 3-arg const completion is RETIRED to a prelude function (arity-aware head
   dispatch: the registered const operator is binary): three(p,e,vu) =
   const(value(p,vu), e) -- the value rule above fires at body parse, so the stored
   body equals this rule's fixpoint. */

/*********** selection Functions *********/

[(collect_by_cond (select        _Cond) _Data) (collect_by_cond (select        _Cond) _Cond _Data)]
[(collect_by_cond (select_uint8  _Cond) _Data) (collect_by_cond (select_uint8  _Cond) _Cond _Data)]
[(collect_by_cond (select_uint16 _Cond) _Data) (collect_by_cond (select_uint16 _Cond) _Cond _Data)]
[(collect_by_cond (select_uint32 _Cond) _Data) (collect_by_cond (select_uint32 _Cond) _Cond _Data)]

[(collect_by_cond (select_with_org_rel        _Cond) _Data) (collect_by_cond (select_with_org_rel        _Cond) _Cond _Data)]
[(collect_by_cond (select_uint8_with_org_rel  _Cond) _Data) (collect_by_cond (select_uint8_with_org_rel  _Cond) _Cond _Data)]
[(collect_by_cond (select_uint16_with_org_rel _Cond) _Data) (collect_by_cond (select_uint16_with_org_rel _Cond) _Cond _Data)]
[(collect_by_cond (select_uint32_with_org_rel _Cond) _Data) (collect_by_cond (select_uint32_with_org_rel _Cond) _Cond _Data)]

[(collect_by_org_rel (select_with_org_rel        _Cond) _Data) (lookup (SubItem (select_with_org_rel        _Cond) "org_rel") _Data)]
[(collect_by_org_rel (select_uint8_with_org_rel  _Cond) _Data) (lookup (SubItem (select_uint8_with_org_rel  _Cond) "org_rel") _Data)]
[(collect_by_org_rel (select_uint16_with_org_rel _Cond) _Data) (lookup (SubItem (select_uint16_with_org_rel _Cond) "org_rel") _Data)]
[(collect_by_org_rel (select_uint32_with_org_rel _Cond) _Data) (lookup (SubItem (select_uint32_with_org_rel _Cond) "org_rel") _Data)]

/* The rules above destructure the SUBSET argument, so they only fire when its structure is
   visible. Since #1180 an item under an IntegrityCheck hands consumers its guarded form,
   (integrity_check <expr> <check>), which hides that structure: the binary spelling then
   found no rule and no binary operator either. Lift the guard to the call, where it means
   the same thing -- the consumer fails when the check fails -- and the subset argument is
   bare again. This peels one guard per iteration: the template's inner call is re-applied
   (AssocList_RepApplyTopEnv), so a second guard, from a second checked ancestor, hoists on
   the next pass, and the bare call finally meets the rules above. */
[(collect_by_cond    (IntegrityCheck _Subset _Check) _Data) (IntegrityCheck (collect_by_cond    _Subset _Data) _Check)]
[(collect_by_org_rel (IntegrityCheck _Subset _Check) _Data) (IntegrityCheck (collect_by_org_rel _Subset _Data) _Check)]

/*********** Elementary funcs  *********/

/* the 2-arg log rule is RETIRED to a prelude function (arity-aware head dispatch:
   the registered log operator is unary): two(x,b) = log(x) / log(b). */
/* plogp, sqr and abs retired to the typed prelude (res/prelude.dms, WP4.5); the
   pow resolvents below carry the sqr expansion inline so pow keys are unchanged. */
[(pow _X 2)                 (mul _X _X)]
[(pow _X 3)                 (mul _X (mul _X _X))]
[(pow _X 4)                 (mul (mul _X _X) (mul _X _X))]
[(pow _X 5)                 (mul _X (pow _X 4))]
[(pow _X 6)                 (mul (mul _X _X) (pow _X 4))]
/* These fast paths match a float literal exponent (2.0 .. 6.0; an integer literal arrives as
   (uint32 2) and goes to the pow operator) and keep unit-aware exact powers (e.g. length^2 -> length^2).
   All other a^b cases (float/runtime/fractional exponents) are handled by the first-class
   pow operator (issue #839, clc/OperAttrBin.cpp); the old catch-all rewrite
   [(pow _X _Y) (exp (mul (log _X) _Y))] is removed because it yielded Null for any
   non-positive base (e.g. 0f^2f). */
/*********** Associative Binary functions *********/

/* the add/mul/or/and unary collapses and N-ary left folds are RETIRED to prelude
   variadic functions, reachable via ARITY-AWARE HEAD DISPATCH: the binary operators
   keep arity 2; argument counts no operator member accepts (1 and >=3) route to the
   same-named prelude function, whose fold bodies spell these rules' exact resolvents.
   The min_elem/max_elem(_fast) unary collapses below STAY: their groups are
   allow_extra_args, so the operator claims every arity >= its minimum and dispatch
   can never fire for them.
   The union fold rule is REMOVED (2026-07-18, Maarten's ruling): the union operator
   itself is variadic (cog_union, allow_extra_args) and implements the same; the
   chained SubItem(union(a,b),'UnionData') spelling is not used by the release tests --
   the precise idiom is union_unit + union_data. Multi-argument union(...) now keys
   FLAT (the operator's own semantics) instead of as a nested chain.
   The MakeDefined unary/2-arg/fold rules are RETIRED to a prelude variadic function
   (see the Missing values section). */

[(min_elem _a1)               _a1]
[(max_elem _a1)               _a1]
[(min_elem_fast _a1)          _a1]
[(max_elem_fast _a1)          _a1]

/* concat is an operator (#1321, clc/dll/src/OperAttrVar.cpp); the prelude keeps
   only its variant without arguments. asList over the rows of a concat becomes
   concat_table, which writes the text without the column of rows in between; the
   separator goes first because a pattern can only take the rest of a list, and
   concat_table_sep_first(sep, a1, .., an) is concat_table(a1, .., an, sep). */

[(asList [concat _ARGS] _SEP)  [concat_table_sep_first [_SEP _ARGS]]]

/*********** switch case   *********/

[[switch [(case (false) _V) _REST]]
							[switch _REST]]
[[switch [(case (true) _V) _REST]]
							_V]
[[switch [(case _c _V) _REST]]
							(iif _c _V [switch _REST])]
[(switch _OTHERWISE)         _OTHERWISE ]

/*********** simplicifaction rules for operations on booleand    *********/

[(eq _X (true) ) _X]
[(eq _X (false)) (not _X)]
[(eq (true)  _X) _X]
[(eq (false) _X) (not _X)]
[(ne _X (false)) _X]
[(ne _X (true) ) (not _X)]
[(ne (false) _X) _X]
[(ne (true)  _X) (not _X)]
[(and _X (true) ) _X]
[(or  _X (false)) _X]
[(and (true)  _X) _X]
[(or  (false) _X) _X]
[(iif _X _THEN (false))(and _X _THEN)]
[(iif _X _THEN (true)) (or  (not _X) _THEN)]
[(iif _X (false) _ELSE)(and (not _X) _ELSE)]
[(iif _X (true)  _ELSE)(or  _X _ELSE)]
[(not (not _X)) _X]
[(not (true)) (false)]
[(not (false)) (true)]

// For NlLater
[(BaseUnit _SI "Bool") (BaseUnit _SI bool)]
[(BaseUnit "" bool) bool]
[(convert 1.0 bool) (true)]
[(convert 0.0 bool) (false)]

/*********** Predicate functions *********/

[(order _a _b) (interval (min_elem _a _b) (max_elem _a _b))]

/* resolvent carries the retired le_or_lhs_null expansion inline (WP4.5): keys unchanged */
[(isOverlapping (interval _a1 _a2)(interval _B1 _B2))
	(and
		(or (le _B1 _a2) (IsNull _B1))
		(or (le _a1 _B2) (IsNull _a1))
	)
]

/* neighbourhood, float_isNearby and point_isNearby retired to the typed prelude
   (res/prelude.dms, WP4.5 tranche 3): their bodies spell order/isOverlapping
   calls, on which the two retained rules above still fire at body parse, so the
   reduced keys equal the old rule chain. */

/* the 3-arg median entry rule is RETIRED to a prelude function (a pure rule head: no
   registered operator): three(a,b,c) = median(a, order(b, c)) -- the retained order
   rule and the interval-destructuring rule below fire at body parse, so the stored
   body equals this rule chain's fixpoint. The destructuring rule stays (retained). */

[(median _a (interval _b _c)) // use guarantee that _b <= _c
	(iif (le _a _b) 
		_b
		(min_elem _a _c)
	)
]
/* the *_or_*_null predicate family retired to the typed prelude (res/prelude.dms, WP4.5) */

/*********** Default arguments *********/

/* ReadValue is RETIRED to a prelude function (a pure rule head: no registered
   operator): ReadValue(s, vu, pos) = ReadArray(s, Void, vu, pos) -- the exact
   resolvent, the Void symbol passing through as the value-type reference. */

/*********** Rescale functions *********/

/* distribute, scalesum, rescale and normalize retired to the typed prelude
   (res/prelude.dms, WP4.5 tranche 2): multi-arity forms dispatch via variant sets */

/*********** Remove symbolic constants from rescale & normalize *********/

[(add _X 0)          _X]
[(sub _X 0)          _X]
/* No rule turns X * (1.0 / Y) into X / Y: 1.0 / Y is valid only for a float64 Y, and for an
   integer Y the rewrite made X * (1.0 / Y) the truncating integer division X / Y, where
   (1.0 / Y) * X fails. */

/*********** Properties        *********/

/* The six property accessors (name/Descr/Expr/Label/STORAGE/EK -> PropValue) are
   RETIRED to prelude.dms functions with meta-reference ('item') parameters: the
   argument now binds as a raw item reference (the same sourceDescr form PropValue's
   calc_never argument gets in a direct call), so PropValue reads the CONFIG item's
   metadata for containers, units and attributes alike, and the reduced key equals
   the direct call's key.
   The '(result _T)' unwrap rule is retired (WP4.5): no config calls result(...) in
   expression position, and the head collided with nested 'result' functions (§5.10). */

/*********** Missing values    *********/

/* MakeDefined is RETIRED to a prelude variadic function (a pure rule head: no
   registered operator): one(a) = a, two(x,y) = iif(IsDefined(x), x, y),
   more(x,y,...rest) = MakeDefined(MakeDefined(x,y), rest). Only the structural
   idempotence collapse below stays: it destructures its ARGUMENT (a function
   cannot), fires at parse as a syntactic normalizer, and its 2-arg output then
   resolves to the prelude function -- rule and function compose, and the
   collapse-corner keys are preserved. It does not match the prelude fold body
   (the pattern requires the same _Y twice). */
[(MakeDefined (MakeDefined _X _Y) _Y) (MakeDefined _X _Y)]

/* replace_value is RETIRED to a prelude variadic function: base = iif(eq(x,v),w,x),
   fold = replace_value(replace_value(x,v,w), rest) -- the exact resolvents. */

/* the 5+-arg replace fold is RETIRED to a prelude variadic function (arity-aware
   head dispatch: the registered replace operator is ternary): more(x,v,w,...rest) =
   replace(replace(x,v,w), rest) -- the exact pairwise left-fold resolvent, with the
   3-arg operator as the recursion's base case. */

/*********** RuimteScanner specifics *********/

/* _Tj never gets negative, but it can get 0; causing _Mj to be zero in the next iteration */
[(claim_divF32  _ADj _Mj) (iif (isPositive _ADj) (div _ADj _Mj) (float32 0 ))]
[(claim_corrF32 _ADj _Mj _Oper) 
                     (iif (eq _Oper (value 0 '/Classifications/OperatorType')) (min_elem (claim_divF32 _ADj _Mj) (float32 1 )) /* resulting _Aj such that: _Mj * _Aj <= _ADj */
                     (iif (eq _Oper (value 1 '/Classifications/OperatorType'))           (claim_divF32 _ADj _Mj)               /* resulting _Aj such that: _Mj * _Aj == _ADj */
                     (iif (eq _Oper (value 2 '/Classifications/OperatorType')) (max_elem (claim_divF32 _ADj _Mj) (float32 1 )) /* resulting _Aj such that: _Mj * _Aj >= _ADj */
                            (float32 1 ) )))]

/*********** Logit funcs       *********/

/* llpart and ll1 retired to the typed prelude (res/prelude.dms, WP4.5) */

/*********** Relational funcs ***********/

[(rjoin _a _b _c)            (lookup (rlookup _a _b) _c)]
/* lookup(rlookup(a, a), c) is not c: rlookup(a, a) gives each row the first row with an equal
   value, and null where a is null, so the lookup equals c only where a is unique and
   defined (#1342). */
/* sort_str, reversed_id and reverse retired to the typed prelude
   (res/prelude.dms, WP4.5 tranche 3) */
/* the multi-argument index and subindex fold rules are DELETED (2026-07-18): they
   were dead as written -- the index resolvent referenced (index_a) as ONE symbol
   (a typo for (index _a)) and both expanded into rank_sorted / sub_rank_sorted
   heads that no rule or operator defines, so any multi-argument use errored at
   reduction anyway. Multi-argument index/subindex now report a clean operator
   arity error (or reach a same-named function via arity-aware head dispatch,
   should one ever be defined). */

/* combine_data was retired to a prelude variadic function, and is since #1293 an
   operator (clc/dll/src/OperUnit.cpp) that checks its relations against the
   factors of the combined unit. */


// [(invert _X)              (rlookup (id (ValuesUnit _X)) _X)]

/*********** Rewrites for pseudo-aggregations ***********/

/* uint32(x / x) is not uint32(1): a division by 0 gives null, and so does null / null, and
   x / x of an attribute is an attribute (#1343). The rules for pointrow(g) / convert(1, u),
   pointcol(g) / convert(1, u) and x / uint32(1) only matched the (uint32 1) that the
   uint32(x / x) rule produced, never a literal 1 (see the note at the top), so they have no
   use without it. */

[(convert (id _E) _E) (id _E)]

// don't aggregate over an id relation; assume that domain is compatible
[(mean  _X (id _E)) _X]
[(modus _X (id _E)) _X]
/* sum(X, id(E)) is not X: sum adds the non-null values, so a group whose only value is null
   gets 0, where mean and modus give null. */

)