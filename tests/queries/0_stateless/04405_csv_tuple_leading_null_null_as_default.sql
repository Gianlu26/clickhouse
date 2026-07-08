-- Tests that a Tuple serialized into separate CSV columns with a leading NULL
-- element (\N) is not mistaken for the whole Tuple being NULL when
-- input_format_null_as_default = 1 (the default). Issue #106247.

SET input_format_csv_deserialize_separate_columns_into_tuple = 1;

-- Leading NULL element, null_as_default = 1 (default). Was losing the row before the fix.
SELECT 'leading null, null_as_default=1';
SELECT * FROM format(CSV, 'x Tuple(Nullable(Int32), Int32)', $$\N,1$$);

-- Both elements Nullable, all NULL combinations round-trip.
SELECT 'nullable combos';
SELECT * FROM format(CSV, 'x Tuple(Nullable(Int32), Nullable(Int32))', $$\N,\N
2,\N
\N,3
4,5$$) ORDER BY x.1, x.2;

-- Three-element tuple with leading NULLs.
SELECT 'three elements';
SELECT * FROM format(CSV, 'x Tuple(Nullable(Int32), Nullable(Int32), Int32)', $$\N,\N,3$$);

-- null_as_default = 0 path is unaffected.
SELECT 'null_as_default=0';
SELECT * FROM format(CSV, 'x Tuple(Nullable(Int32), Int32)', $$\N,1$$) SETTINGS input_format_null_as_default = 0;

-- deserialize_separate_columns_into_tuple = 0 path (tuple as a single quoted field) is unaffected.
SELECT 'separate_columns=0';
SELECT * FROM format(CSV, 'x Tuple(Nullable(Int32), Int32)', $$"(NULL,1)"$$) SETTINGS input_format_csv_deserialize_separate_columns_into_tuple = 0;

-- A plain non-Tuple column with \N still becomes the default (null_as_default preserved).
SELECT 'plain column null_as_default';
SELECT * FROM format(CSV, 'x Int32', $$\N
7$$) ORDER BY x;

-- Outer Nullable(Tuple(...)) with enable_nullable_tuple_type = 1: a leading NULL element
-- (\N followed by the tuple delimiter) must not be mistaken for the whole Tuple being NULL,
-- while a bare \N at the end of the record is the whole Tuple being NULL.
SELECT 'outer nullable tuple';
SELECT * FROM format(CSV, 'x Nullable(Tuple(Nullable(Int32), Int32))', $$\N
\N,2
3,4$$) SETTINGS enable_nullable_tuple_type = 1;

-- Outer Nullable(Tuple(...)) with a LowCardinality(Nullable(String)) leading element.
SELECT 'outer nullable tuple lc element';
SELECT * FROM format(CSV, 'x Nullable(Tuple(LowCardinality(Nullable(String)), Int32))', $$\N,1$$) SETTINGS enable_nullable_tuple_type = 1;

-- input_format_csv_use_default_on_bad_values = 1 must not pre-strip a separate-column Tuple
-- to a single CSV field, so the leading NULL element still round-trips.
SELECT 'use_default_on_bad_values, non-nullable tuple';
SELECT * FROM format(CSV, 'x Tuple(Nullable(Int32), Int32)', $$\N,1$$) SETTINGS input_format_csv_use_default_on_bad_values = 1;

SELECT 'use_default_on_bad_values, outer nullable tuple';
SELECT * FROM format(CSV, 'x Nullable(Tuple(Nullable(Int32), Int32))', $$\N,1$$) SETTINGS enable_nullable_tuple_type = 1, input_format_csv_use_default_on_bad_values = 1;

-- input_format_csv_use_default_on_bad_values = 1 with a BAD element inside a separate-column
-- Tuple sitting between other top-level columns: the whole logical Tuple must be defaulted and
-- parsing must continue to the next top-level column (b), not raise INCORRECT_DATA. Issue #106247.
SELECT 'use_default_on_bad_values, bad tuple element between columns';
SELECT * FROM format(CSV, 'a UInt8, t Tuple(Nullable(Int32), Int32), b UInt8', $$1,\N,foo,2$$) SETTINGS input_format_csv_use_default_on_bad_values = 1, input_format_csv_deserialize_separate_columns_into_tuple = 1, input_format_null_as_default = 1;

SELECT 'use_default_on_bad_values, bad second tuple element between columns';
SELECT * FROM format(CSV, 'a UInt8, t Tuple(Nullable(Int32), Int32), b UInt8', $$1,5,bad,2$$) SETTINGS input_format_csv_use_default_on_bad_values = 1, input_format_csv_deserialize_separate_columns_into_tuple = 1, input_format_null_as_default = 1;

-- A valid separate-column Tuple between other columns still round-trips under use_default_on_bad_values.
SELECT 'use_default_on_bad_values, valid tuple between columns';
SELECT * FROM format(CSV, 'a UInt8, t Tuple(Nullable(Int32), Int32), b UInt8', $$1,\N,7,2$$) SETTINGS input_format_csv_use_default_on_bad_values = 1, input_format_csv_deserialize_separate_columns_into_tuple = 1, input_format_null_as_default = 1;
