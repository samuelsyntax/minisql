-- Comments can contain semicolons, apostrophes, and SQL keywords.
CREATE TABLE "query data" (id INT, grp TEXT(2), "label; text" TEXT(25));
INSERT INTO "query data" VALUES (3, 'AA', 'third'); INSERT INTO "query data" VALUES (-2, 'AA', 'negative');
INSERT INTO "query data" VALUES (9223372036854775807, 'BB', 'maximum');
INSERT INTO "query data" VALUES (-9223372036854775808, 'BB', 'minimum');
INSERT INTO "query data" VALUES (0, 'CC', 'it''s; -- text /* too */');
/* This is not a statement: DELETE FROM "query data"; */
SELECT [label; text] FROM "query data" ORDER BY grp, id DESC LIMIT +2 OFFSET 1;
SELECT DISTINCT grp FROM "query data" ORDER BY 1 DESC LIMIT 1, 2;
SELECT DISTINCT grp FROM "query data" LIMIT -1 OFFSET -5;
SELECT id FROM "query data" WHERE grp == 'AA' OR grp = 'BB' AND id < 0 ORDER BY 1;
SELECT id FROM "query data" WHERE (grp = 'AA' OR grp = 'BB') AND id < 0 ORDER BY id;
SELECT COUNT(*) FROM "query data" LIMIT 1;
SELECT COUNT(*) FROM "query data" LIMIT 0;
SELECT id FROM "query data" LIMIT 2 OFFSET 4;
SELECT id FROM "query data" WHERE id == 0 LIMIT 0;
SELECT id FROM "query data" ORDER BY 2;
SELECT id FROM "query data" LIMIT 'bad';
CREATE TABLE ids (grp TEXT(3)); INSERT INTO ids VALUES ('AA'); INSERT INTO ids VALUES ('AAX');
SELECT "query data".id FROM "query data" JOIN ids ON "query data".grp = ids.grp ORDER BY "query data".id DESC LIMIT 3;
BEGIN;
UPDATE "query data" SET grp = 'ZZ' WHERE id = 3 OR (id < 0 AND grp = 'BB');
DELETE FROM "query data" WHERE (grp = 'ZZ' OR grp = 'CC') AND id <= 0;
SELECT id FROM "query data" ORDER BY id;
ROLLBACK;
SELECT [label; text] FROM "query data" WHERE id = 0 -- the final statement needs no semicolon
