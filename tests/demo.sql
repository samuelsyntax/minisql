CREATE TABLE students (id INT, name TEXT(20), dept TEXT(10));
CREATE TABLE courses (cid INT, title TEXT(20), student_id INT);
INSERT INTO students VALUES (1, 'Ada', 'CS');
INSERT INTO students VALUES (2, 'Tunde', 'EE');
INSERT INTO students VALUES (3, 'Ngozi', 'CS');
INSERT INTO courses VALUES (10, 'Databases', 1);
INSERT INTO courses VALUES (11, 'Circuits', 2);
INSERT INTO courses VALUES (12, 'Algorithms', 1);
.tables
.schema students
SELECT * FROM students;
SELECT name FROM students WHERE dept = 'CS' AND id > 1;
SELECT students.name, courses.title FROM students JOIN courses ON students.id = courses.student_id;
SELECT COUNT(*) FROM students WHERE dept = 'CS';
UPDATE students SET dept = 'SE' WHERE name = 'Ngozi';
DELETE FROM students WHERE id = 2;
SELECT * FROM students;
INSERT INTO students VALUES ('x', 1, 2);
SELECT * FROM students;
BEGIN;
INSERT INTO students VALUES (99, 'Temp', 'XX');
SELECT COUNT(*) FROM students;
ROLLBACK;
SELECT COUNT(*) FROM students;
BEGIN;
INSERT INTO students VALUES (2573, 'Kept', 'YY');
COMMIT;
SELECT * FROM students;
