BEGIN
  FOR i IN 1 .. 45000 LOOP
    INSERT INTO olrt_swpres.t VALUES (1000 + i, RPAD('row ' || i || ' ', 3800, 'x'));
  END LOOP;
END;
/
COMMIT;
UPDATE olrt_swpres.t SET txt = 'after' WHERE id = 1;
COMMIT;
