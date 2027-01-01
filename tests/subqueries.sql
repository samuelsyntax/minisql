DROP TABLE ids;
DROP TABLE results;
CREATE TABLE source_data (id INT, label TEXT(10));
CREATE TABLE copied_data (id INT NOT NULL UNIQUE, label TEXT(10));
INSERT INTO source_data VALUES (1, 'a'), (2, 'b'), (3, NULL), (4, 'a'), (5, 'e');
SELECT 1 AS one, NULL AS nothing, 'text' AS word;
SELECT id FROM source_data WHERE id IN (SELECT id FROM source_data WHERE id BETWEEN 2 AND 3) ORDER BY id;
SELECT id FROM source_data WHERE id NOT IN (SELECT NULL UNION ALL SELECT 2) ORDER BY id;
SELECT id FROM source_data WHERE id NOT IN (SELECT id FROM source_data WHERE id > 9) ORDER BY id LIMIT 2;
SELECT id FROM source_data WHERE EXISTS (SELECT 1 FROM source_data WHERE label IS NULL) AND id < 3 ORDER BY id;
SELECT id FROM source_data WHERE id = (SELECT id FROM source_data ORDER BY id DESC LIMIT 2);
SELECT (SELECT label FROM source_data WHERE id > 9) AS missing, (SELECT MAX(id) FROM source_data) AS last;
SELECT bucket, n FROM (SELECT label AS bucket, COUNT(*) AS n FROM source_data GROUP BY label) d WHERE n > 1;
SELECT s.id, t.label FROM (SELECT id FROM source_data WHERE id < 3) AS s
LEFT JOIN (SELECT id, label FROM source_data WHERE id = 1) AS t ON s.id = t.id ORDER BY s.id;
SELECT 2 AS value UNION SELECT 1 UNION SELECT 2 ORDER BY value DESC;
SELECT id FROM source_data WHERE id <= 3
INTERSECT SELECT id FROM source_data WHERE id >= 2
EXCEPT SELECT 3 ORDER BY 1;
INSERT INTO copied_data (label, id) SELECT label, id FROM source_data WHERE id <= 3 ORDER BY id DESC;
INSERT INTO copied_data SELECT id, label FROM source_data WHERE id >= 3;
SELECT id, label FROM copied_data ORDER BY id;
BEGIN;
INSERT INTO source_data SELECT id, label FROM source_data WHERE id = 2;
SELECT COUNT(*) AS copies FROM source_data WHERE id = 2;
ROLLBACK;
UPDATE source_data SET label = 'changed' WHERE label IN (SELECT label FROM source_data WHERE id = 1);
DELETE FROM source_data WHERE id IN (SELECT id FROM source_data WHERE label = 'changed');
SELECT id FROM source_data ORDER BY id;
WITH first_row(key, description) AS (SELECT id, label FROM source_data ORDER BY id LIMIT 1),
     all_keys(key) AS (SELECT key FROM first_row UNION ALL SELECT 5)
SELECT key FROM all_keys WHERE key IN (SELECT id FROM source_data) ORDER BY key;
WITH incoming(key, description) AS (SELECT 9, 'new')
INSERT INTO copied_data SELECT key, description FROM incoming;
WITH target(key) AS (SELECT 9) UPDATE copied_data SET label = 'using cte' WHERE id IN (SELECT key FROM target);
WITH target(key) AS (SELECT 2) DELETE FROM copied_data WHERE id IN (SELECT key FROM target);
SELECT a.id, b.id FROM source_data a FULL OUTER JOIN copied_data b ON a.id = b.id AND b.id <> 3
ORDER BY a.id NULLS LAST, b.id;
SELECT COUNT(*) AS matches FROM (SELECT 1 AS p UNION ALL SELECT 2) a CROSS JOIN (SELECT 1 AS q UNION ALL SELECT 3) b
WHERE a.p < b.q;
SELECT a.id FROM source_data a WHERE EXISTS (SELECT 1 FROM copied_data b WHERE b.id = a.id) ORDER BY a.id;
SELECT a.id FROM source_data a WHERE a.id NOT IN (SELECT b.id FROM copied_data b WHERE b.id >= a.id) ORDER BY a.id;
SELECT a.id FROM source_data a WHERE a.id = (SELECT MAX(b.id) FROM copied_data b WHERE b.id <= a.id) ORDER BY a.id;
SELECT a.id, (SELECT COUNT(*) FROM copied_data b WHERE b.id <= a.id) AS smaller
FROM source_data a ORDER BY smaller DESC, a.id;
SELECT DISTINCT (SELECT MIN(b.id) FROM copied_data b WHERE b.id <= a.id) AS first_id
FROM source_data a ORDER BY first_id;
SELECT EXISTS (SELECT id FROM source_data WHERE id = 3) AS present;
DROP TABLE teams;
CREATE TABLE measurements AS SELECT 1 AS id, 1.25 AS score UNION ALL SELECT 2, 2.5e0;
.schema measurements
INSERT INTO measurements SELECT 3, 3;
SELECT id FROM measurements WHERE score > 1.5 ORDER BY id;
SELECT SUM(score) AS total, AVG(score) AS mean FROM measurements;
SELECT (SELECT id, label FROM source_data) AS invalid;
SELECT 1 UNION SELECT 2, 3;
