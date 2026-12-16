UPDATE olrt_ddlmig.t SET c2 = 'before' WHERE id = 1;
COMMIT;
-- the default is stored in SYS.COL$ too: fills the free space of the cluster block, so the next longer row has to migrate
BEGIN
  FOR i IN 2 .. 30 LOOP
    EXECUTE IMMEDIATE 'ALTER TABLE olrt_ddlmig.t MODIFY (c' || i || ' DEFAULT SUBSTR(''' || RPAD('x', 200, 'x') || ''', 1, 5))';
  END LOOP;
END;
/
BEGIN
  FOR i IN 2 .. 150 LOOP
    EXECUTE IMMEDIATE 'ALTER TABLE olrt_ddlmig.t MODIFY (c' || i || ' NOT NULL)';
  END LOOP;
END;
/
UPDATE olrt_ddlmig.t SET c2 = 'after', c75 = 'after', c150 = 'after' WHERE id <= 5;
DELETE FROM olrt_ddlmig.t WHERE id = 6;
COMMIT;
