require_relative 'sql_helper'

describe 'Tuplephant CLI' do
  include SqlHelper

  it 'shows the new name and supported commands without opening a database' do
    out, err, status = Open3.capture3('./tuplephant', '--help')
    expect(status).to be_success
    expect(err).to be_empty
    expect(out).to start_with('Tuplephant')
    expect(out).to include('--sql', '--serve', '--backup', '--export-legacy')
  end

  it 'reports the same version as the build without opening a file' do
    version = File.read('src/version.h')[/"(.+)"/,1]
    out, err, status = Open3.capture3('./tuplephant','--version')
    expect(status).to be_success, err
    expect(out.chomp).to eq("Tuplephant #{version}")
  end

  it 'lets scripts continue to read and write the same file through ./db' do
    execute('CREATE TABLE t (id INT PRIMARY KEY); INSERT INTO t VALUES (1);')
    out, err, status = Open3.capture3('./db', '--sql', @file,
                                     stdin_data: 'SELECT id FROM t; INSERT INTO t VALUES (2);')
    expect(status).to be_success, err
    expect(out.lines(chomp: true)).to include('1', 'INSERT 0 1')
    expect(execute('SELECT id FROM t ORDER BY id;')).to eq(['id', '1', '2', 'SELECT 2'])
  end
end
