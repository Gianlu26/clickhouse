-- Tags: no-fasttest
-- no-fasttest: Arrow and ORC formats are not available in fasttest builds

-- Reading a flattened Tuple subcolumn (e.g. `s.v`) from an Arrow/ArrowStream/ORC file whose
-- column is a nullable struct must return the nested data, not column defaults.
-- Regression for https://github.com/ClickHouse/ClickHouse/issues/109726 (caused by #101272).

-- { echo }

SET allow_experimental_nullable_tuple_type = 1;
SET engine_file_truncate_on_insert = 1;

-- Single-field nullable struct, flattened subcolumn read (the reported case: expected 42, not 0)
INSERT INTO FUNCTION file(currentDatabase() || '_04401.arrow', 'Arrow') SELECT CAST(tuple(42), 'Nullable(Tuple(v Int32))') AS s;
SELECT * FROM file(currentDatabase() || '_04401.arrow', 'Arrow', '`s.v` Int32');
INSERT INTO FUNCTION file(currentDatabase() || '_04401.arrowstream', 'ArrowStream') SELECT CAST(tuple(42), 'Nullable(Tuple(v Int32))') AS s;
SELECT * FROM file(currentDatabase() || '_04401.arrowstream', 'ArrowStream', '`s.v` Int32');

-- Multiple rows, multiple fields, with a NULL struct row
INSERT INTO FUNCTION file(currentDatabase() || '_04401_multi.arrow', 'Arrow')
SELECT c0 FROM values('c0 Nullable(Tuple(a UInt32, b String))', (1, 'x'), NULL, (3, 'z'));
SELECT `c0.a`, `c0.b` FROM file(currentDatabase() || '_04401_multi.arrow', 'Arrow', '`c0.a` UInt32, `c0.b` String') ORDER BY `c0.a`;

-- Read the subcolumn as Nullable so the struct null is preserved instead of turning into a default
SELECT `c0.a` FROM file(currentDatabase() || '_04401_multi.arrow', 'Arrow', '`c0.a` Nullable(UInt32)') ORDER BY `c0.a` NULLS LAST;

-- Nested tuple inside nullable struct: deep flattened subcolumn read
INSERT INTO FUNCTION file(currentDatabase() || '_04401_nested.arrow', 'Arrow')
SELECT c0 FROM values('c0 Nullable(Tuple(inner Tuple(x UInt32, y String), z UInt64))', ((10, 'a'), 100), NULL, ((30, 'c'), 300));
SELECT `c0.inner.x`, `c0.inner.y`, `c0.z` FROM file(currentDatabase() || '_04401_nested.arrow', 'Arrow', '`c0.inner.x` UInt32, `c0.inner.y` String, `c0.z` UInt64') ORDER BY `c0.inner.x`;

-- Full-column read still works (baseline, unchanged)
SELECT s.v FROM file(currentDatabase() || '_04401.arrow', 'Arrow', 's Nullable(Tuple(v Int32))');
