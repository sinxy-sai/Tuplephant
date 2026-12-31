require_relative 'sql_helper'

describe 'catalog and CSV' do
  include SqlHelper

  before do
    execute("CREATE TABLE t(id INT PRIMARY KEY, name TEXT DEFAULT 'hi', flag BOOL, x REAL);
             CREATE UNIQUE INDEX names ON t(name,flag);")
  end

  def import(csv)
    Open3.capture3('./tuplephant', '--import-csv', @file, 't', stdin_data: csv)
  end

  def export
    data, err, status = Open3.capture3('./tuplephant','--export-csv',@file,'t')
    expect(status).to be_success, err
    data
  end

  it 'exposes metadata and reports private writes and cache counters' do
    expect(execute('DESCRIBE t;')).to include('id | bigint | false | true | true | false | NULL',
      'name | text | true | false | false | true | NULL')
    expect(execute('SHOW INDEXES;')).to include('t | names | true | name, flag')
    output = execute('BEGIN; INSERT INTO t(id) VALUES(1); SAVEPOINT a; SHOW STATS; ROLLBACK;')
    counts = output[-3].split(' | ').map(&:to_i)
    expect(counts.size).to eq(6)
    expect(counts).to all(be > 0)
  end

  it 'round trips CRLF, embedded line breaks, quotes, empty strings and nulls' do
    data = "id,name,flag,x\r\n1,\"a,\"\"b\r\nc\",true,1.25\r\n2,\"\",false,-1.5\r\n3,,,"
    _, err, status = import(data)
    expect(status).to be_success, err
    expect(err).to include('COPY 3')
    first = export
    expect(first).to include("1,\"a,\"\"b\r\nc\",true,1.25\n2,\"\",false,-1.5\n3,,,\n")
    execute('DELETE FROM t;')
    expect(import(first).last).to be_success
    expect(export).to eq(first)
  end

  it 'rolls back the entire file on type, header, constraint and format errors' do
    ["2,b,bad,3", "1,b,false,9", "2,a,true,0", "2,b", "2,\"broken", "2,x,true,NaN"].each do |bad|
      expect(import("id,name,flag,x\n1,a,true,1\n#{bad}").last).not_to be_success
    end
    expect(import("name,id,flag,x\n").last).not_to be_success
    expect(export).to eq("id,name,flag,x\n")
  end
end
